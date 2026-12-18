#include "tp/adapters/clock.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/square_off.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <utility>

namespace tp::engine {

void Engine::resume_square_off() {
  if (!running_ || running_->kind != "square_off") {
    return;
  }
  const std::int64_t deadline = // a phase re-entered after a restart: a fresh one (ADR-0004)
      adapters::deadline_after(clock_->now_ns(), config_.dispatch_deadline_ns);
  SquaringOff squaring{.first_new = orders_.empty() ? 1 : orders_.rbegin()->first + 1,
                       .buckets = {}};
  for (const OperationStep &step : running_->steps) { // in the order first set
    SquaringBucket &bucket = squaring.buckets.emplace_back(SquaringBucket{
        .bucket = step.bucket,
        .close_key = std::format("sq:{}:{}", running_->id, squaring.buckets.size() + 1),
        .orders = {}});
    if (const auto state = domain::parse_square_off_state(step.state)) {
      const auto found = buckets_.find(step.bucket);
      bucket.outcome = domain::recorded_outcome(
          *state, step.detail,
          found == buckets_.end() ? domain::Quantity{} : found->second.platform_net);
      bucket.recorded = true;
      continue;
    }
    bucket.cancel_sent = saved_cancels(step.detail);
    bucket.deadline_ns = deadline;
    bucket.resumed = true; // its orders: at each step (reselect)
  }
  squaring_ = std::move(squaring);
}

void Engine::reselect(SquaringBucket &bucket, std::uint64_t first_new) const {
  const auto end = orders_.lower_bound(first_new);
  for (auto it = orders_.begin(); it != end; ++it) {
    const auto &[id, order] = *it;
    if (bucket_of(order.params) != bucket.bucket || std::ranges::contains(bucket.orders, id)) {
      continue;
    }
    const bool close = domain::is_square_off_close(order, bucket.close_key);
    if (close) {
      bucket.close_order = id; // also when the crash came before its step was saved
    }
    if (close || std::ranges::contains(bucket.cancel_sent, id) ||
        !domain::settled(order, reported_filled(id))) {
      bucket.orders.push_back(id);
    }
  }
}

} // namespace tp::engine
