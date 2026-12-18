#include "tp/engine/engine.hpp"

#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/event_sink.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace tp::engine {

Engine::Engine(EngineConfig config, Journal &journal, adapters::BrokerAdapter &adapter,
               adapters::Clock &clock, EventSink &sink)
    : config_(std::move(config)), journal_(&journal), adapter_(&adapter), clock_(&clock),
      sink_(&sink) {}

store::Result<Engine> Engine::open(EngineConfig config, Journal &journal,
                                   adapters::BrokerAdapter &adapter, adapters::Clock &clock,
                                   EventSink &sink) {
  Engine engine(std::move(config), journal, adapter, clock, sink);
  return engine.recover().transform([&] {
    adapter.resync();
    return std::move(engine);
  });
}

store::Result<void> Engine::recover() {
  auto tx = journal_->begin();
  auto state = tx.and_then([&](const store::Transaction & /*tx*/) { return journal_->load_all(); });
  if (!state) {
    return std::unexpected(std::move(state.error()));
  }
  if (auto marked = recover_orders(*state); !marked) {
    return marked;
  }
  auto audited = journal_->events_of(kConflictKinds);
  if (!audited) {
    return std::unexpected(std::move(audited.error()));
  }
  for (const auto &[kind, detail] : *audited) {
    conflicts_.insert(conflict_key(kind, detail));
  }
  for (const auto &[bucket, net] : state->platform_nets) {
    buckets_[bucket].platform_net = net;
  }
  for (const FillRecord &fill : state->fills) { // ours or not: only our account's are recorded
    reported_[fill.bucket].fill_ns =
        std::max(reported_[fill.bucket].fill_ns, fill.fill.provider_ns);
  }
  for (const AmbiguousBucket &ambiguous : state->ambiguous) {
    buckets_[ambiguous.bucket].ambiguous = true;
  }
  for (const Deployment &deployment : state->deployments) {
    deployments_.emplace(deployment.id, deployment);
  }
  running_ = std::move(state->running);
  resume_square_off();
  return std::move(*tx).commit();
}

store::Result<void> Engine::recover_orders(JournalState &state) {
  for (OrderRecord &record : state.orders) {
    domain::Order &order =
        orders_.emplace(record.order.engine_order_id, std::move(record.order)).first->second;
    const bool sending = order.status == domain::OrderStatus::pending_submit;
    const bool cancelling = order.cancel_pending && !order.cancel_unconfirmed;
    if (!sending && !cancelling) {
      continue;
    }
    if (sending) {
      order.status = domain::OrderStatus::unknown;
    }
    order.cancel_unconfirmed |= cancelling;
    ++order.revision;
    if (auto written = write(order, sending ? "recovered_unknown" : "cancel_unconfirmed");
        !written) {
      return written;
    }
  }
  for (const ActionRecord &action : state.actions) {
    if (action.action.kind == ActionKind::modify) {
      if (auto kept = recover_modify(action); !kept) {
        return kept;
      }
      continue;
    }
    if (action.action.status != ActionStatus::pending) {
      continue;
    }
    const domain::Order &order = orders_.at(action.action.engine_order_id); // stays pending (D2)
    cancels_[order.engine_order_id] = {.action_id = action.id, .deadline_ns = 0};
    if (auto ended = close_cancel(order); !ended) { // a final order's: ended now
      return ended;
    }
    forget_cancel(order);
  }
  return {};
}

store::Result<void> Engine::recover_modify(const ActionRecord &action) {
  ActionRecord &kept = modifies_.emplace(action.id, action).first->second;
  if (kept.action.status == ActionStatus::pending) {
    if (auto marked = end_action(action.id, "action_unknown", ActionStatus::unknown); !marked) {
      return marked;
    }
    kept.action.status = ActionStatus::unknown;
  }
  domain::Order &order = orders_.at(kept.action.engine_order_id);
  if (kept.action.status == ActionStatus::unknown && order.modify_pending) {
    order.modify_quantity = kept.action.quantity; // it may still be applied (IMPL-251)
    modifying_[order.engine_order_id] = {.action_id = action.id};
    reports_[order.engine_order_id].guarded = true; // no report shown its terms yet (shown_modify)
  }
  return {};
}

std::optional<std::int64_t> Engine::next_deadline() const {
  std::optional<std::int64_t> earliest;
  const auto take = [&](std::int64_t deadline_ns) {
    earliest = std::min(earliest.value_or(deadline_ns), deadline_ns);
  };
  for (const auto &[id, waiting] : pending_) {
    take(waiting.deadline_ns);
  }
  for (const auto &[id, open] : cancels_) {
    if (!orders_.at(id).cancel_unconfirmed) {
      take(open.deadline_ns);
    }
  }
  for (const auto &[id, open] : modifying_) {
    if (open.deadline_ns) {
      take(*open.deadline_ns);
    }
  }
  if (squaring_) {
    for (const SquaringBucket &bucket : squaring_->buckets) {
      if (!bucket.outcome && bucket.deadline_ns) {
        take(*bucket.deadline_ns);
      }
    }
  }
  return earliest;
}

void Engine::tick(std::int64_t now_ns) {
  for (const adapters::BrokerEvent &event : adapter_->poll(now_ns)) {
    if (const auto *tick = std::get_if<adapters::Tick>(&event)) {
      const LastTick latest{.price = tick->last_price, .provider_ns = tick->provider_ns};
      const auto [kept, added] = last_tick_.try_emplace(tick->instrument, latest);
      if (!added && kept->second.provider_ns <= tick->provider_ns) {
        kept->second = latest;
      }
      sink_->on_tick(*tick);
    } else if (const auto *accepted = std::get_if<adapters::SubmitAccepted>(&event)) {
      on_update(accepted->engine_order_id, {.broker_order_id = accepted->broker_order_id,
                                            .status = domain::OrderStatus::working,
                                            .filled = domain::Quantity(0)});
    } else if (const auto *rejected = std::get_if<adapters::SubmitRejected>(&event)) {
      on_update(rejected->engine_order_id,
                {.broker_order_id = {},
                 .status = domain::OrderStatus::rejected,
                 .filled = domain::Quantity(0),
                 .reject_reason = rejected->reason.empty() // an empty one is none
                                      ? std::nullopt
                                      : std::optional{rejected->reason}});
    } else if (const auto *reported = std::get_if<adapters::OrderUpdate>(&event)) {
      if (const auto id = match(reported->tag, reported->update.broker_order_id)) {
        on_update(*id, reported->update, reported);
      }
    } else if (const auto *modified = std::get_if<adapters::ModifyResult>(&event)) {
      on_modify(*modified);
    } else if (const auto *cancelled = std::get_if<adapters::CancelResult>(&event)) {
      on_cancel(*cancelled);
    } else if (const auto *fill = std::get_if<adapters::BrokerFill>(&event)) {
      on_fill(*fill);
    } else if (const auto *position = std::get_if<adapters::AccountPosition>(&event)) {
      on_position(*position);
    }
  }
  expire_dispatches(now_ns);
  expire_cancels(now_ns);
  expire_modifies(now_ns);
  advance_square_off(now_ns);
}

} // namespace tp::engine
