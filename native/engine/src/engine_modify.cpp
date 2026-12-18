#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_cap.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tp::engine {

namespace {
domain::OrderTerms terms_of(const OrderAction &action) { // a modify's new values
  return {.quantity = action.quantity, .price = action.price, .trigger = action.trigger};
}
} // namespace

ModifyReply Engine::modify(const ModifyCommand &command) {
  using enum domain::RejectCode;
  auto key = domain::RequestKey::parse(command.request_key);
  if (!key) {
    return refuse(invalid_argument, "invalid request key");
  }
  if (!command.quantity && !command.price && !command.trigger) {
    return refuse(invalid_argument, "no new value");
  }
  const OrderAction action{.engine_order_id = command.engine_order_id,
                           .kind = ActionKind::modify,
                           .scope = command.scope,
                           .request_key = std::move(key),
                           .quantity = command.quantity,
                           .price = command.price,
                           .trigger = command.trigger};
  // One transaction for the lookup and the record; a refusal rolls it back.
  auto tx = journal_->begin();
  if (!tx) {
    return refuse(internal, tx.error().message);
  }
  // Looked up first, so a retry gets its action even if the order is final now.
  const auto held = journal_->find_action_key(action);
  if (!held) {
    return refuse(internal, held.error().message);
  }
  if (const std::optional<DuplicateKey> &taken = *held) {
    if (!taken->same_params) {
      return refuse(key_conflict, "request key already used with other values");
    }
    const ActionRecord &stored = modifies_.at(taken->existing); // every modify is kept
    return Modified{.order = orders_.at(stored.action.engine_order_id), .action = stored};
  }
  auto found = owned(command.scope, command.deployment_id, command.engine_order_id);
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  domain::Order &kept = **found;
  if (domain::is_terminal(kept.status) || !domain::broker_known(kept)) {
    return refuse(not_modifiable);
  }
  if (kept.cancel_pending || kept.modify_pending) {
    return refuse(action_pending);
  }
  if (auto refused = check_modify(kept, action)) {
    return std::unexpected(std::move(*refused));
  }
  domain::Order order = kept;
  order.modify_pending = true;
  order.modify_quantity = action.quantity;
  ++order.revision;
  ActionRecord record{.action = action};
  auto committed =
      journal_->insert_order_action(action)
          .and_then([&](const KeyedInsert &inserted) {
            record.id = std::get<std::uint64_t>(inserted); // looked up free
            return write(order, "modify_requested",
                         std::format("{} {}", journal_->tag(order.engine_order_id), record.id));
          })
          .and_then([&] {
            hit(FaultPoint::before_modify_commit);
            return std::move(*tx).commit();
          });
  if (!committed) { // IMPL-222 makes it a fatal fault
    return refuse(internal, committed.error().message);
  }
  hit(FaultPoint::after_modify_commit);
  kept = std::move(order);
  modifies_.emplace(record.id, record);
  modifying_[command.engine_order_id] = {
      .action_id = record.id,
      .deadline_ns = adapters::deadline_after(clock_->now_ns(), config_.dispatch_deadline_ns)};
  adapter_->modify({.action_id = record.id,
                    .broker_order_id = kept.broker_order_id.value_or(""),
                    .terms = terms_of(action)});
  sink_->on_order(kept);
  return Modified{.order = kept, .action = std::move(record)};
}

std::optional<Rejection> Engine::check_modify(const domain::Order &order,
                                              const OrderAction &action) const {
  using enum domain::RejectCode;
  const domain::Quantity quantity = action.quantity.value_or(order.resolved.quantity);
  if (quantity < order.filled) {
    return Rejection{.code = invalid_argument,
                     .message = std::format("quantity {} is below the filled {}", quantity.units(),
                                            order.filled.units())};
  }
  domain::OrderParams params = domain::repriced(order.params, terms_of(action)); // the new terms
  params.quantity = quantity;
  const auto spec = adapter_->instrument_spec(params.instrument);
  if (!spec || !domain::validate(params, *spec)) {
    return Rejection{.code = invalid_argument, .message = "invalid order parameters"};
  }
  const auto rest = quantity.sub(order.filled); // what may still fill once modified
  if (rest && *rest > domain::Quantity{}) {
    const auto view = view_of(bucket_of(params), params.side, order.engine_order_id);
    if (!view) {
      return view.error();
    }
    if (const auto resolved = domain::check_purpose(params.purpose, params.side, *rest, *view);
        !resolved) {
      return Rejection{.code = resolved.error(), .message = {}};
    }
  }
  const auto last = last_tick_.find(params.instrument);
  const auto within = domain::check_cap(
      config_.cap, params, quantity,
      last == last_tick_.end() ? std::nullopt : std::optional{last->second.price});
  if (!within) {
    return Rejection{.code = within.error(), .message = {}};
  }
  return std::nullopt;
}

bool Engine::modify_in(std::uint64_t engine_order_id, ActionStatus status) const {
  const auto open = modifying_.find(engine_order_id);
  return open != modifying_.end() && modifies_.at(open->second.action_id).action.status == status;
}

void Engine::expire_modifies(std::int64_t now_ns) {
  for (auto &[id, open] : modifying_) {
    if (!open.deadline_ns || !adapters::is_due(*open.deadline_ns, now_ns)) {
      continue; // once UNKNOWN: never resent
    }
    auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
      return end_action(open.action_id, "modify_unknown", ActionStatus::unknown).and_then([&] {
        return std::move(tx).commit();
      });
    });
    if (committed) { // else retried at the next tick (IMPL-222: fatal)
      modifies_.at(open.action_id).action.status = ActionStatus::unknown;
      open.deadline_ns.reset();
    }
  }
}

std::optional<Engine::ShownModify> Engine::open_modify(std::uint64_t engine_order_id) const {
  const auto open = modifying_.find(engine_order_id);
  if (open == modifying_.end()) {
    return std::nullopt;
  }
  return ShownModify{.action_id = open->second.action_id,
                     .terms = terms_of(modifies_.at(open->second.action_id).action),
                     .reason = {}};
}

// reports_ is advanced before the caller's commit: harmless if it fails, as it holds only what the
// broker reported.
std::optional<Engine::ShownModify> Engine::shown_modify(const domain::Order &order,
                                                        const adapters::OrderUpdate &reported) {
  ReportsSeen &seen = reports_[order.engine_order_id];
  const std::int64_t at = reported.provider_ns;
  const bool stale = at < seen.latest_ns;
  seen.latest_ns = std::max(seen.latest_ns, at);
  if (!stale && at > 0 && seen.guarded && domain::terms_shown(order, reported.terms)) {
    seen.barrier_ns = std::max(seen.barrier_ns.value_or(at), at);
  }
  auto shown = open_modify(order.engine_order_id);
  if (stale || !shown) {
    return std::nullopt;
  }
  const domain::OrderStatus status = reported.update.status;
  const auto applied =
      domain::modify_shown(order, shown->terms, status, reported.terms,
                           domain::live_report_counts(at, seen.guarded, seen.barrier_ns));
  if (!applied) {
    return std::nullopt;
  }
  shown->applied = *applied;
  shown->reason = *applied ? "" : std::string{to_string(status)};
  shown->shown_ns = at;
  return shown;
}

std::optional<Engine::ShownModify> Engine::conflicted(domain::Order &order,
                                                      const domain::Order &kept) const {
  auto shown = domain::is_terminal(kept.status) ? open_modify(kept.engine_order_id) : std::nullopt;
  if (shown) {
    order = kept;
    shown->reason = "order_update_conflict";
    shown->overfill = domain::apply_modify(order, false, shown->terms);
  }
  return shown;
}

store::Result<std::optional<AmbiguousBucket>>
Engine::end_shown(const std::optional<ShownModify> &shown, const domain::Order &order) {
  if (!shown) {
    return std::nullopt;
  }
  return end_modify(shown->action_id, shown->applied, shown->reason).and_then([&] {
    return mark_ambiguous(shown->overfill, bucket_of(order.params), "OVERFILL");
  });
}

store::Result<void> Engine::end_modify(std::uint64_t action_id, bool applied,
                                       std::string_view reason) {
  return end_action(action_id, applied ? "modify_confirmed" : "modify_rejected",
                    applied ? ActionStatus::confirmed : ActionStatus::rejected, reason);
}

void Engine::close_modify(std::uint64_t action_id, bool applied, std::string_view reason,
                          std::int64_t shown_ns) {
  ActionRecord &record = modifies_.at(action_id);
  record.action.status = applied ? ActionStatus::confirmed : ActionStatus::rejected;
  record.reject_reason = std::string{reason};
  const std::uint64_t id = record.action.engine_order_id;
  modifying_.erase(id);
  if (applied) {
    ReportsSeen &seen = reports_[id];
    seen.guarded = true;
    seen.barrier_ns = shown_ns > 0 ? std::optional{shown_ns} : std::nullopt;
  }
}

void Engine::forget_reports(const domain::Order &order) {
  if (domain::is_terminal(order.status) && !modifying_.contains(order.engine_order_id)) {
    reports_.erase(order.engine_order_id);
  }
}

// An open (pending or UNKNOWN) action takes the first answer. apply_modify sets
// the order; once final, its open cancel ends (close_cancel); an overfill marks the bucket
// ambiguous OVERFILL.
void Engine::on_modify(const adapters::ModifyResult &result) {
  const auto open = modifies_.find(result.action_id);
  if (open == modifies_.end() || (open->second.action.status != ActionStatus::pending &&
                                  open->second.action.status != ActionStatus::unknown)) {
    return; // replayed, or ended already
  }
  const OrderAction &action = open->second.action;
  domain::Order &kept = orders_.at(action.engine_order_id);
  domain::Order order = kept;
  const bool overfill = domain::apply_modify(order, result.accepted, terms_of(action));
  const std::string_view reason = result.accepted ? std::string_view{} : result.reason;
  std::optional<AmbiguousBucket> marked;
  auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    return end_modify(result.action_id, result.accepted, reason)
        .and_then([&] {
          return overfill ? write(order, "modify_overfill") : journal_->update_order(order);
        })
        .and_then([&] { return close_cancel(order); })
        .and_then([&] { return mark_ambiguous(overfill, bucket_of(order.params), "OVERFILL"); })
        .and_then([&](std::optional<AmbiguousBucket> &&now) {
          marked = std::move(now);
          return std::move(tx).commit();
        });
  });
  if (!committed) {
    return; // the modify stays pending (IMPL-222: fatal)
  }
  close_modify(result.action_id, result.accepted, reason);
  kept = std::move(order);
  forget_cancel(kept);
  forget_reports(kept);
  sink_->on_order(kept);
  adopt(marked);
}

} // namespace tp::engine
