#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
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

#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>

namespace tp::engine {

std::unexpected<Rejection> Engine::refuse(domain::RejectCode code, std::string message) {
  return std::unexpected(Rejection{.code = code, .message = std::move(message)});
}

SubmitResult Engine::check(const SubmitCommand &command, domain::RequestKey key,
                           bool capped) const {
  using enum domain::RejectCode;
  if (auto refused = gate(command.scope, command.deployment_id)) {
    return std::unexpected(std::move(*refused));
  }
  const domain::OrderParams &params = command.params;
  const auto spec = adapter_->instrument_spec(params.instrument);
  if (!spec) {
    return refuse(invalid_argument,
                  std::format("unknown instrument {}", params.instrument.value()));
  }
  if (!domain::validate(params, *spec)) {
    return refuse(invalid_argument, "invalid order parameters");
  }
  const auto view = view_of(bucket_of(params), params.side);
  if (!view) {
    return std::unexpected(view.error());
  }
  const auto resolved = domain::check_purpose(params.purpose, params.side, params.quantity, *view);
  if (!resolved) {
    return refuse(resolved.error());
  }
  if (!resolved->quantity.is_multiple_of(spec->lot_size)) { // a full-position exit (ADR-0005)
    return refuse(invalid_argument,
                  std::format("resolved quantity {} is not a multiple of lot size {}",
                              resolved->quantity.units(), spec->lot_size.units()));
  }
  const auto last = last_tick_.find(params.instrument);
  if (capped) {
    const auto within = domain::check_cap(
        config_.cap, params, resolved->quantity,
        last == last_tick_.end() ? std::nullopt : std::optional{last->second.price});
    if (!within) {
      return refuse(within.error());
    }
  }
  return domain::Order{.scope = command.scope,
                       .request_key = std::move(key),
                       .params = params,
                       .resolved = *resolved,
                       .broker_order_id = std::nullopt};
}

std::expected<domain::BucketView, Rejection>
Engine::view_of(const domain::BucketKey &bucket, domain::Side side, std::uint64_t except) const {
  const auto found = buckets_.find(bucket);
  domain::BucketView view = found == buckets_.end() ? domain::BucketView{} : found->second;
  if (view.ambiguous) { // exits there are sized by the broker net and the resting exits (Q4)
    view.broker_net = fresh_broker_net(bucket);
    const auto rest = resting(bucket, side, except);
    if (!rest) {
      return refuse(domain::RejectCode::internal, "resting quantity overflows");
    }
    view.resting_opposite = *rest;
  }
  return view;
}

std::optional<domain::Quantity> Engine::resting(const domain::BucketKey &bucket, domain::Side side,
                                                std::uint64_t except) const {
  domain::Quantity total;
  for (const auto &[id, order] : orders_) {
    if (id == except || order.resolved.side != side || domain::is_terminal(order.status) ||
        order.params.instrument != bucket.instrument || order.params.product != bucket.product) {
      continue;
    }
    const auto sum = total.add(domain::left(order));
    if (!sum) {
      return std::nullopt;
    }
    total = *sum;
  }
  return total;
}

store::Result<KeyedInsert> Engine::record(domain::Order &order, store::Transaction tx) {
  auto inserted = journal_->insert_order_intent(config_.account, order);
  const auto *id = inserted ? std::get_if<std::uint64_t>(&*inserted) : nullptr;
  if (id == nullptr) {
    return inserted; // a taken key or an error; tx rolls back
  }
  order.engine_order_id = *id;
  auto audit = journal_->append_event(clock_->now_ns(), "order_intent", journal_->tag(*id));
  if (!audit) {
    return std::unexpected(std::move(audit.error()));
  }
  hit(FaultPoint::before_intent_commit);
  return std::move(tx).commit().transform([&] { return *inserted; });
}

void Engine::submit(const SubmitCommand &command, SubmitReply reply) {
  submit(command, std::move(reply), true);
}

void Engine::submit(const SubmitCommand &command, SubmitReply reply, bool capped) {
  auto key = domain::RequestKey::parse(command.request_key);
  if (!key) {
    reply(refuse(domain::RejectCode::invalid_argument, "invalid request key"));
    return;
  }
  // One transaction for the lookup and the record; a reply before record rolls it back.
  auto tx = journal_->begin();
  if (!tx) {
    reply(refuse(domain::RejectCode::internal, tx.error().message));
    return;
  }
  // Looked up before the checks, so a retry gets its order even if they would now refuse it.
  const auto held = journal_->find_order_key(command.scope, *key, command.params);
  if (!held) {
    reply(refuse(domain::RejectCode::internal, held.error().message));
    return;
  }
  if (const std::optional<DuplicateKey> &taken = *held) {
    reply(replay(*taken));
    return;
  }
  auto order = check(command, std::move(*key), capped);
  if (!order) {
    reply(order);
    return;
  }
  // A failed commit has an unknown outcome (Transaction): IMPL-222 makes it a fatal fault.
  const auto recorded = record(*order, std::move(*tx));
  if (!recorded) {
    reply(refuse(domain::RejectCode::internal, recorded.error().message));
    return;
  }
  if (std::holds_alternative<DuplicateKey>(*recorded)) { // looked up free in the same transaction
    reply(refuse(domain::RejectCode::internal, "request key taken during submit"));
    return;
  }
  hit(FaultPoint::after_intent_commit);
  const std::uint64_t id = order->engine_order_id;
  pending_.emplace(id, Pending{.reply = std::move(reply),
                               .deadline_ns = adapters::deadline_after(
                                   clock_->now_ns(), config_.dispatch_deadline_ns)});
  const domain::Order &kept = orders_.emplace(id, std::move(*order)).first->second;
  adapter_->submit({.engine_order_id = id,
                    .tag = journal_->tag(id),
                    .params = kept.params,
                    .resolved = kept.resolved});
  hit(FaultPoint::after_adapter_submit);
}

} // namespace tp::engine
