#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace tp::engine {

std::expected<domain::Order *, Rejection> Engine::owned(std::string_view scope,
                                                        const std::string &deployment_id,
                                                        std::uint64_t engine_order_id) {
  if (auto refused = gate(scope, deployment_id)) {
    return std::unexpected(std::move(*refused));
  }
  const auto found = orders_.find(engine_order_id);
  if (found == orders_.end() || // "operator" is reserved: never a client's scope (session)
      (scope != kOperatorScope && found->second.scope != scope)) {
    return refuse(domain::RejectCode::unknown_order);
  }
  return &found->second;
}

OrderResult Engine::cancel(const CancelCommand &command) {
  auto found = owned(command.scope, command.deployment_id, command.engine_order_id);
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  domain::Order &kept = **found;
  domain::Order order = kept;
  if (domain::is_terminal(order.status) || order.cancel_pending) {
    return order; // idempotent: nothing is sent again
  }
  if (!domain::broker_known(order)) {
    return refuse(domain::RejectCode::not_cancellable);
  }
  if (modify_in(order.engine_order_id, ActionStatus::pending)) { // not once UNKNOWN (ADR-0006 B)
    return refuse(domain::RejectCode::action_pending);
  }
  order.cancel_pending = true;
  ++order.revision;
  std::uint64_t action_id = 0;
  auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    return journal_
        ->insert_order_action({.engine_order_id = order.engine_order_id,
                               .kind = ActionKind::cancel,
                               .scope = order.scope})
        .and_then([&](const KeyedInsert &inserted) {
          action_id = std::get<std::uint64_t>(inserted); // unkeyed: never a taken key
          return write(order, "cancel_requested");
        })
        .and_then([&] {
          hit(FaultPoint::before_cancel_commit);
          return std::move(tx).commit();
        });
  });
  if (!committed) { // IMPL-222 makes it a fatal fault
    return refuse(domain::RejectCode::internal, committed.error().message);
  }
  hit(FaultPoint::after_cancel_commit);
  kept = std::move(order);
  cancels_[command.engine_order_id] = {
      .action_id = action_id,
      .deadline_ns = adapters::deadline_after(clock_->now_ns(), config_.dispatch_deadline_ns)};
  adapter_->cancel({.action_id = action_id, .broker_order_id = kept.broker_order_id.value_or("")});
  sink_->on_order(kept);
  return kept;
}

store::Result<void> Engine::end_action(std::uint64_t action_id, std::string_view kind,
                                       ActionStatus status, std::string_view reason) {
  const std::string detail =
      reason.empty() ? std::to_string(action_id) : std::format("{} {}", action_id, reason);
  return journal_->update_order_action(action_id, status, reason).and_then([&] {
    return event(kind, detail);
  });
}

store::Result<void> Engine::close_cancel(const domain::Order &order) {
  const auto open =
      domain::is_terminal(order.status) ? cancels_.find(order.engine_order_id) : cancels_.end();
  if (open == cancels_.end()) {
    return {};
  }
  const bool cancelled = order.status == domain::OrderStatus::cancelled;
  return cancelled ? end_action(open->second.action_id, "cancel_confirmed", ActionStatus::confirmed)
                   : end_action(open->second.action_id, "cancel_rejected", ActionStatus::rejected,
                                to_string(order.status));
}

// An answer is taken once; a final order's cancel is ended by its status (close_cancel).
void Engine::on_cancel(const adapters::CancelResult &result) {
  const auto open = std::ranges::find_if(cancels_, [&](const auto &entry) {
    return entry.second.action_id == result.action_id && !entry.second.accepted;
  });
  if (open == cancels_.end()) {
    return; // replayed, accepted already, or ended by the order's final status
  }
  domain::Order &kept = orders_.at(open->first);
  if (domain::is_terminal(kept.status)) {
    return; // defensive: a final order's cancel is ended already
  }
  if (result.accepted) { // the action ends with the order's final status
    auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
      return event("cancel_accepted", std::to_string(result.action_id)).and_then([&] {
        return std::move(tx).commit();
      });
    });
    open->second.accepted = committed.has_value(); // its deadline still runs
    return;
  }
  domain::Order order = kept;
  order.cancel_pending = false;
  order.cancel_unconfirmed = false;
  ++order.revision;
  auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    return end_action(result.action_id, "cancel_rejected", ActionStatus::rejected, result.reason)
        .and_then([&] { return journal_->update_order(order); })
        .and_then([&] { return std::move(tx).commit(); });
  });
  if (!committed) {
    return; // the cancel stays open (IMPL-222: fatal)
  }
  cancels_.erase(open);
  kept = std::move(order);
  sink_->on_order(kept);
}

void Engine::expire_cancels(std::int64_t now_ns) {
  for (const auto &[id, open] : cancels_) {
    domain::Order &kept = orders_.at(id);
    if (!adapters::is_due(open.deadline_ns, now_ns) || kept.cancel_unconfirmed) {
      continue; // marked once: never resent
    }
    domain::Order order = kept;
    order.cancel_unconfirmed = true;
    ++order.revision;
    auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
      return write(order, "cancel_unconfirmed").and_then([&] { return std::move(tx).commit(); });
    });
    if (!committed) {
      continue; // retried at the next tick (IMPL-222: fatal)
    }
    kept = std::move(order);
    sink_->on_order(kept);
  }
}

} // namespace tp::engine
