#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tp::engine {

store::Result<void> Engine::write(const domain::Order &order, std::string_view kind,
                                  std::string_view detail) {
  const std::string tag = journal_->tag(order.engine_order_id);
  const std::string_view reason = // only a rejection's event names its reason
      order.reject_reason && kind == "order_rejected" ? *order.reject_reason : std::string_view{};
  const std::string text = reason.empty() ? tag : std::format("{} {}", tag, reason);
  return journal_->update_order(order).and_then(
      [&] { return event(kind, detail.empty() ? text : detail); });
}

store::Result<void> Engine::event(std::string_view kind, std::string_view detail) {
  return journal_->append_event(clock_->now_ns(), kind, detail)
      .transform([](std::uint64_t /*event*/) {});
}

// A report showing the order's open modify applied or not ends it in the same transaction
// (domain::apply_report), rejected with the reported status; an overfill marks the bucket OVERFILL.
void Engine::on_update(std::uint64_t engine_order_id, const domain::BrokerOrderUpdate &update,
                       const adapters::OrderUpdate *reported) {
  const auto found = orders_.find(engine_order_id);
  if (found == orders_.end()) {
    return;
  }
  domain::Order order = found->second;
  // Not the order's: another kept order holds the broker order id it names, or the order has
  // another one. A final update of the order's is kept for D5 even when its status conflicts.
  const bool ours = !claimed_by_other(engine_order_id, update.broker_order_id) &&
                    !domain::names_other_order(order, update);
  if (!ours) { // the order is kept as it is
    audit_conflict(engine_order_id, update);
    forget_reports(found->second);
    return;
  }
  if (domain::is_terminal(update.status)) {
    broker_filled_[engine_order_id] = std::max(broker_filled_[engine_order_id], update.filled);
  }
  auto shown = reported != nullptr ? shown_modify(order, *reported) : std::nullopt;
  const domain::UpdateOutcome outcome =
      shown ? domain::apply_report(order, update, shown->terms, shown->applied, shown->overfill)
            : domain::apply_update(order, update);
  if (outcome == domain::UpdateOutcome::conflict) { // the order is kept as it is
    audit_conflict(engine_order_id, update);
    shown = conflicted(order, found->second); // but a final order's open modify ends
    if (!shown) {
      forget_reports(found->second);
      return;
    }
  }
  const bool applied = outcome == domain::UpdateOutcome::applied || shown;
  std::optional<AmbiguousBucket> marked;
  if (applied) {
    auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
      return write_update(order, found->second, outcome == domain::UpdateOutcome::applied)
          .and_then([&] { return close_cancel(order); })
          .and_then([&] { return end_shown(shown, order); })
          .and_then([&](std::optional<AmbiguousBucket> &&now) {
            marked = std::move(now);
            return std::move(tx).commit();
          });
    });
    if (!committed) {
      // The order stays as it was and the reply gets the error, as for a failed submit commit.
      // A failed commit has an unknown outcome (Transaction): IMPL-222 makes it a fatal fault.
      if (auto waiting = pending_.extract(engine_order_id)) {
        waiting.mapped().reply(refuse(domain::RejectCode::internal, committed.error().message));
      }
      return;
    }
    found->second = std::move(order);
    forget_cancel(found->second);
    if (shown) {
      close_modify(shown->action_id, shown->applied, shown->reason, shown->shown_ns);
    }
  }
  forget_reports(found->second);
  answer(found->second);
  if (applied) {
    sink_->on_order(found->second);
    adopt(marked);
  }
  if (domain::is_terminal(found->second.status)) {
    check_position(bucket_of(found->second.params));
  }
}

// Only the broker order id is new when the status did not move (a final order learning it); an
// order whose report only ended its modify is updated without an event of its own.
store::Result<void> Engine::write_update(const domain::Order &order, const domain::Order &was,
                                         bool applied) {
  const bool moved = order.status != was.status;
  if (!moved && !applied) {
    return journal_->update_order(order);
  }
  return write(order, moved ? std::format("order_{}", to_string(order.status))
                            : std::string{"order_broker_id"});
}

// All the report holds, so another report of the order is another conflict (conflicts_).
void Engine::audit_conflict(std::uint64_t engine_order_id,
                            const domain::BrokerOrderUpdate &update) {
  const std::string detail =
      std::format("{} {} {} {}{}{}", journal_->tag(engine_order_id), to_string(update.status),
                  update.broker_order_id, update.filled.units(), update.reject_reason ? " " : "",
                  update.reject_reason.value_or(""));
  if (std::string key = conflict_key(kOrderUpdateConflict, detail);
      !conflicts_.contains(key) && audit(kOrderUpdateConflict, detail)) {
    conflicts_.insert(std::move(key));
  }
}

void Engine::expire_dispatches(std::int64_t now_ns) {
  for (auto next = pending_.begin(); next != pending_.end();) {
    if (!adapters::is_due(next->second.deadline_ns, now_ns)) {
      ++next;
      continue;
    }
    auto waiting = pending_.extract(next++);
    domain::Order &kept = orders_.at(waiting.key());
    // A safety net: answer() leaves only PENDING_SUBMIT orders here. Never regress another.
    if (kept.status != domain::OrderStatus::pending_submit) {
      waiting.mapped().reply(kept);
      continue;
    }
    domain::Order order = kept;
    order.status = domain::OrderStatus::unknown; // it may have reached the broker: never resent
    ++order.revision;
    auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
      return write(order, "order_unknown").and_then([&] { return std::move(tx).commit(); });
    });
    if (!committed) { // as for a failed result commit (IMPL-222: fatal)
      waiting.mapped().reply(refuse(domain::RejectCode::internal, committed.error().message));
      continue;
    }
    kept = std::move(order);
    waiting.mapped().reply(kept);
    sink_->on_order(kept);
  }
}

} // namespace tp::engine
