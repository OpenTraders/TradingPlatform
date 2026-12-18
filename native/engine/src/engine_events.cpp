#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"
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

using domain::FillOutcome;

namespace {
std::string describe(const domain::BucketKey &bucket) {
  return std::format("{} {}", bucket.instrument.value(), to_string(bucket.product));
}
} // namespace

std::optional<std::uint64_t> Engine::match(const std::optional<std::string> &tag,
                                           std::string_view broker_order_id) const {
  if (const auto id = tag ? journal_->order_id(*tag) : std::nullopt; id && orders_.contains(*id)) {
    return id;
  }
  if (!broker_order_id.empty()) { // linear: only for an event without our tag
    for (const auto &[id, order] : orders_) {
      if (order.broker_order_id == broker_order_id) {
        return id;
      }
    }
  }
  return std::nullopt;
}

bool Engine::claimed_by_other(std::uint64_t engine_order_id,
                              std::string_view broker_order_id) const {
  if (orders_.at(engine_order_id).broker_order_id == broker_order_id) {
    return false; // its own: no scan (broker order ids are unique among kept orders)
  }
  const auto holder = match(std::nullopt, broker_order_id);
  return holder && *holder != engine_order_id;
}

void Engine::answer(const domain::Order &order) {
  if (order.status == domain::OrderStatus::pending_submit) {
    return;
  }
  if (auto waiting = pending_.extract(order.engine_order_id)) {
    waiting.mapped().reply(order);
  }
}

bool Engine::audit(std::string_view kind, std::string_view detail) {
  return journal_->begin()
      .and_then([&](store::Transaction &&tx) {
        return journal_->append_event(clock_->now_ns(), kind, detail)
            .and_then([&](std::uint64_t /*event*/) { return std::move(tx).commit(); });
      })
      .has_value();
}

domain::BucketKey Engine::bucket_of(const domain::OrderParams &params) const {
  return {.account = config_.account, .instrument = params.instrument, .product = params.product};
}

bool Engine::settled(const domain::BucketKey &bucket) const {
  return std::ranges::all_of(orders_, [&](const auto &entry) {
    const auto &[id, order] = entry;
    return bucket_of(order.params) != bucket || domain::settled(order, reported_filled(id));
  });
}

std::optional<domain::Quantity> Engine::reported_filled(std::uint64_t id) const {
  const auto found = broker_filled_.find(id);
  return found == broker_filled_.end() ? std::nullopt : std::optional{found->second};
}

std::optional<domain::Quantity> Engine::fresh_broker_net(const domain::BucketKey &bucket) const {
  const auto found = reported_.find(bucket);
  if (found == reported_.end() || found->second.position_ns <= found->second.fill_ns) {
    return std::nullopt;
  }
  return found->second.net;
}

// An AccountPosition of another account than ours is ignored, and so is one older (provider_ns)
// than the bucket's latest. Otherwise its net is kept in reported_ (used only while fresh), then
// check_position. That runs again whenever an update finds an order of the bucket final, and
// after each counted platform fill (on_fill).
void Engine::on_position(const adapters::AccountPosition &position) {
  if (position.bucket.account != config_.account) {
    return;
  }
  Reported &reported = reported_[position.bucket];
  if (position.provider_ns < reported.position_ns) {
    return;
  }
  reported.position_ns = position.provider_ns;
  reported.net = position.net;
  check_position(position.bucket);
}

// On settled evidence (settled, and the broker net reported after the bucket's last recorded
// fill, ours or not), a broker net other than the platform net marks the bucket ambiguous
// POSITION_MISMATCH with a "broker_position" audit event, in one transaction, then on_ambiguous.
// Nothing else is written, so repeated reports add nothing.
void Engine::check_position(const domain::BucketKey &bucket) {
  const domain::BucketView &view = buckets_[bucket];
  const std::optional<domain::Quantity> broker_net = fresh_broker_net(bucket);
  if (!broker_net || view.ambiguous || *broker_net == view.platform_net || !settled(bucket)) {
    return;
  }
  std::optional<AmbiguousBucket> marked;
  const auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    return journal_
        ->append_event(clock_->now_ns(), "broker_position",
                       std::format("{} {} platform {}", describe(bucket), broker_net->units(),
                                   view.platform_net.units()))
        .and_then([&](std::uint64_t /*event*/) {
          return mark_ambiguous(true, bucket, "POSITION_MISMATCH");
        })
        .and_then([&](std::optional<AmbiguousBucket> &&now) {
          marked = std::move(now);
          return std::move(tx).commit();
        });
  });
  if (committed) {
    adopt(marked);
  }
}

// The in-memory flag is checked first, so a bucket recovered or adopted as ambiguous is not
// written again.
store::Result<std::optional<AmbiguousBucket>>
Engine::mark_ambiguous(bool when, const domain::BucketKey &bucket, std::string_view reason) {
  using Marked = std::optional<AmbiguousBucket>;
  if (const auto found = buckets_.find(bucket);
      !when || (found != buckets_.end() && found->second.ambiguous)) {
    return Marked{};
  }
  const std::int64_t now_ns = clock_->now_ns();
  return journal_->set_bucket_ambiguous(bucket, reason, now_ns)
      .and_then([&](bool marked) -> store::Result<Marked> {
        if (!marked) { // held before this transaction, so no rollback removes it
          buckets_[bucket].ambiguous = true;
          return Marked{};
        }
        return journal_
            ->append_event(now_ns, "bucket_ambiguous",
                           std::format("{} {}", describe(bucket), reason))
            .transform([&](std::uint64_t /*event*/) {
              return Marked{AmbiguousBucket{
                  .bucket = bucket, .reason = std::string{reason}, .since_ns = now_ns}};
            });
      });
}

void Engine::adopt(const std::optional<AmbiguousBucket> &mark) {
  if (mark) {
    buckets_[mark->bucket].ambiguous = true;
    sink_->on_ambiguous(*mark);
  }
}

// A fill that counts for no order, never applied. An external or invalid storable fill is
// recorded without an order and marks reported.bucket EXTERNAL_FILL in the same transaction, with
// the fill fault points around its commit; a conflict is not recorded. Once committed, a recorded
// fill makes an older broker position of its bucket stale. Then the audit event,
// on_fill_error (not for a plain external fill) and on_ambiguous. A replay of a recorded fill
// changes nothing, and so does a conflict audited before (the same fill_conflict detail), also
// after a restart: each conflict is reported on first sight only.
void Engine::refuse_fill(const adapters::BrokerFill &reported, Refusal refusal,
                         std::string_view what) {
  const bool conflict = refusal == Refusal::conflict;
  std::string_view kind = refusal == Refusal::external ? "fill_external" : "fill_invalid";
  // A fill without an id or with a quantity <= 0 cannot be stored: only its event is.
  const bool storable =
      !reported.fill.broker_fill_id.empty() && reported.fill.quantity > domain::Quantity{};
  bool stored = false;
  bool new_conflict = false; // audited now, so remembered in conflicts_ once committed
  std::optional<AmbiguousBucket> marked;
  auto recorded = journal_->begin().and_then([&](store::Transaction &&tx) {
    store::Result<FillInsert> added = conflict ? FillInsert::conflict : FillInsert::inserted;
    if (!conflict && storable) {
      added = journal_->insert_fill({.broker = std::string{adapter_->broker()},
                                     .engine_order_id = std::nullopt,
                                     .broker_order_id = reported.broker_order_id,
                                     .bucket = reported.bucket,
                                     .fill = reported.fill,
                                     .overfill = false});
    }
    return added.and_then([&](FillInsert record) -> store::Result<FillInsert> {
      if (record == FillInsert::duplicate) {
        return record; // recorded and reported before
      }
      if (record == FillInsert::conflict) {
        kind = kFillConflict;
        if (conflicts_.contains(conflict_key(kind, what))) {
          return FillInsert::duplicate; // reported before: nothing is written
        }
        new_conflict = true;
      }
      stored = storable && record == FillInsert::inserted;
      return journal_->append_event(clock_->now_ns(), kind, what)
          .and_then([&](std::uint64_t /*event*/) {
            return mark_ambiguous(stored, reported.bucket, "EXTERNAL_FILL");
          })
          .and_then([&](std::optional<AmbiguousBucket> &&now) {
            marked = std::move(now);
            hit(FaultPoint::before_fill_commit, stored);
            return std::move(tx).commit();
          })
          .transform([&] { return record; });
    });
  });
  if (!recorded || *recorded == FillInsert::duplicate) {
    return;
  }
  hit(FaultPoint::after_fill_commit, stored);
  if (new_conflict) {
    conflicts_.insert(conflict_key(kind, what));
  }
  if (stored) { // an older broker position no longer counts it (AccountPosition)
    Reported &bucket = reported_[reported.bucket];
    bucket.fill_ns = std::max(bucket.fill_ns, reported.fill.provider_ns);
  }
  if (kind != "fill_external") {
    sink_->on_fill_error(reported, kind);
  }
  adopt(marked);
}

// A fill of a platform order (match), in one transaction (ADR-0004): apply_fill on a copy of
// the order; if counted (applied, applied_overfill), insert_fill with the order and the overfill
// flag, the order and a "fill" or "fill_overfill" audit event, and the copy is adopted only
// once committed; a duplicate changes nothing. A fill that makes the order final ends its open
// cancel in that transaction (close_cancel). Then the bucket's platform net moves (overfills
// too), a waiting reply gets the order (answer), then on_order, on_fill and on_position. A fill
// of another bucket than its order's, or naming a broker order id another kept order holds, is
// not the order's: invalid (apply_fill checks the order's own id, and learns one it lacks).
// Invalid and conflicting fills go to refuse_fill, and so does a fill matching no order (external).
// A fill of another account than ours is only logged, as a "fill_foreign_account" audit event. An
// overfill marks the bucket ambiguous OVERFILL in the fill's transaction, then on_ambiguous
// after on_position. A failed commit changes nothing: resync delivers the fill again (C5;
// IMPL-222: fatal).
void Engine::on_fill(const adapters::BrokerFill &reported) {
  const domain::Fill &fill = reported.fill;
  if (reported.bucket.account != config_.account) { // not recorded, marks nothing
    audit("fill_foreign_account",
          std::format("{} {} {} {} {}", reported.bucket.account, fill.broker_fill_id,
                      to_string(fill.side), fill.quantity.units(), describe(reported.bucket)));
    return;
  }
  const std::string_view named = // the broker order id it names (an empty one is none)
      reported.broker_order_id ? std::string_view{*reported.broker_order_id} : std::string_view{};
  const auto id = match(reported.tag, named);
  const std::string what =
      std::format("{} {} {} {}", id ? journal_->tag(*id) : "-", fill.broker_fill_id,
                  to_string(fill.side), fill.quantity.units());
  if (!id) { // a fill without our order identity
    refuse_fill(reported, Refusal::external, std::format("{} {}", what, describe(reported.bucket)));
    return;
  }
  domain::Order &kept = orders_.at(*id);
  const domain::BucketKey bucket = bucket_of(kept.params);
  if (reported.bucket != bucket || claimed_by_other(*id, named)) { // not the order's
    refuse_fill(reported, Refusal::invalid, what);
    return;
  }
  domain::Order order = kept;
  const domain::FillOutcome outcome = domain::apply_fill(order, fill, named);
  if (outcome == FillOutcome::duplicate) {
    return;
  }
  domain::Quantity &net = buckets_[bucket].platform_net;
  const auto moved = domain::add_fill(net, fill.side, fill.quantity);
  const bool overfill = outcome == FillOutcome::applied_overfill;
  if ((outcome != FillOutcome::applied && !overfill) || !moved) {
    refuse_fill(reported, outcome == FillOutcome::conflict ? Refusal::conflict : Refusal::invalid,
                what);
    return;
  }
  std::optional<AmbiguousBucket> marked; // OVERFILL, once
  const auto counted = [](FillInsert added) {
    return added == FillInsert::inserted || added == FillInsert::attached;
  };
  auto inserted = journal_->begin().and_then([&](store::Transaction &&tx) {
    return journal_
        ->insert_fill({.broker = std::string{adapter_->broker()},
                       .engine_order_id = id,
                       .broker_order_id = reported.broker_order_id,
                       .bucket = bucket,
                       .fill = fill,
                       .overfill = overfill})
        .and_then([&](FillInsert added) -> store::Result<FillInsert> {
          if (!counted(added)) {
            return added; // the journal disagrees with the order's fills: tx rolls back
          }
          return write(order, overfill ? "fill_overfill" : "fill", what)
              .and_then([&] { return close_cancel(order); }) // made FILLED: rejected filled
              .and_then([&] { return mark_ambiguous(overfill, bucket, "OVERFILL"); })
              .and_then([&](std::optional<AmbiguousBucket> &&now) {
                marked = std::move(now);
                hit(FaultPoint::before_fill_commit);
                return std::move(tx).commit();
              })
              .transform([&] { return added; });
        });
  });
  if (!inserted) {
    return;
  }
  if (!counted(*inserted)) {
    refuse_fill(reported, Refusal::conflict, what);
    return;
  }
  hit(FaultPoint::after_fill_commit);
  kept = std::move(order);
  forget_cancel(kept);
  forget_reports(kept);
  net = *moved;
  reported_[bucket].fill_ns = std::max(reported_[bucket].fill_ns, fill.provider_ns);
  answer(kept);
  sink_->on_order(kept);
  sink_->on_fill(kept, fill);
  sink_->on_position(bucket, net);
  adopt(marked);
  check_position(bucket); // a final order's last fill may settle the bucket
}

} // namespace tp::engine
