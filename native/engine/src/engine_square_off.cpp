#include "tp/adapters/clock.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/domain/square_off.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <expected>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace tp::engine {

using domain::SquareOffStepKind;

constexpr std::string_view kCancelSent = "cancel_sent"; // a running step's detail: its cancels

SquareOffResult Engine::square_off() {
  if (running_) { // the running one: nothing new starts
    return SquareOffStatus{.operation = *running_, .state = OperationState::running};
  }
  std::optional<Deployment> stopped; // stopped first (D6), committed with the operation
  if (const auto found = active(); found != deployments_.end()) {
    stopped =
        Deployment{.id = found->first, .state = DeploymentState::stopped, .reason = "SQUARE_OFF"};
  }
  std::map<domain::BucketKey, std::vector<std::uint64_t>> selected;
  for (const auto &[bucket, view] : buckets_) {
    if (view.platform_net != domain::Quantity{}) {
      selected[bucket];
    }
  }
  for (const auto &[id, order] : orders_) {
    if (!domain::settled(order, reported_filled(id))) { // not final, or missing fills
      selected[bucket_of(order.params)].push_back(id);
    }
  }
  const std::int64_t now = clock_->now_ns();
  Operation operation{.kind = "square_off",
                      .deployment_id = stopped ? stopped->id : "", // "": none was ACTIVE
                      .created_ns = now};
  for (const auto &[bucket, ids] : selected) {
    operation.steps.push_back({.bucket = bucket, .state = "cancelling", .detail = "selected"});
  }
  auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    return (stopped ? record(*stopped, "algo_stopped") : store::Result<void>{})
        .and_then([&] {
          return journal_->create_operation(operation.kind, operation.deployment_id, now);
        })
        .and_then([&](std::uint64_t id) {
          operation.id = id;
          return event("square_off_started", std::to_string(id));
        })
        .and_then([&] { return save_steps(operation.id, operation.steps); })
        .and_then([&] { return std::move(tx).commit(); });
  });
  if (!committed) { // IMPL-222: fatal
    return refuse(domain::RejectCode::internal, committed.error().message);
  }
  if (stopped) {
    keep(*stopped);
  }
  SquaringOff squaring{.first_new = orders_.empty() ? 1 : orders_.rbegin()->first + 1,
                       .buckets = {}};
  for (auto &[bucket, ids] : selected) { // the close key by the bucket's 1-based step index
    squaring.buckets.push_back(
        {.bucket = bucket,
         .close_key = std::format("sq:{}:{}", operation.id, squaring.buckets.size() + 1),
         .orders = std::move(ids)});
  }
  running_ = std::move(operation);
  squaring_ = std::move(squaring);
  advance_square_off(now);
  if (running_) {
    return SquareOffStatus{.operation = *running_, .state = OperationState::running};
  }
  return finished_ ? SquareOffResult{*finished_} : refuse(domain::RejectCode::internal);
}

void Engine::advance_square_off(std::int64_t now_ns) {
  if (!squaring_ || !running_) {
    return; // none running
  }
  SquaringOff &squaring = *squaring_;
  Operation &operation = *running_;
  std::vector<OperationStep> changed; // saved together, with the operation's end when all done
  for (auto &&[bucket, step] : std::views::zip(squaring.buckets, operation.steps)) { // same order
    if (bucket.recorded) {
      continue; // done before a restart: its step is kept as recorded
    }
    advance_bucket(bucket, squaring.first_new, now_ns);
    if (OperationStep saved = saved_step(bucket); saved != step) {
      changed.push_back(std::move(saved));
    }
  }
  std::optional<SquareOffStatus> finished;
  if (std::ranges::all_of(squaring.buckets, [](const auto &b) { return b.outcome.has_value(); })) {
    finished = finished_square_off(squaring, operation);
  }
  if (changed.empty() && !finished) {
    return;
  }
  const std::uint64_t id = operation.id;
  auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    auto written = save_steps(id, changed);
    if (finished) {
      const bool complete = finished->state == OperationState::complete;
      written =
          written
              .and_then([&] {
                return journal_->update_operation(id, finished->state, finished->operation.detail);
              })
              .and_then([&] {
                return event("square_off_finished",
                             std::format("{} {}", id, complete ? "complete" : "incomplete"));
              });
    }
    return written.and_then([&] { return std::move(tx).commit(); });
  });
  if (!committed) {
    return; // all retried at the next tick (IMPL-222: fatal)
  }
  for (OperationStep &saved : changed) {
    const auto stored = std::ranges::find(operation.steps, saved.bucket, &OperationStep::bucket);
    *stored = std::move(saved); // each bucket has a step from the start
  }
  if (finished) {
    finished->operation.steps = std::move(operation.steps);
    finished_ = std::move(finished);
    running_.reset();
    squaring_.reset();
  }
}

void Engine::advance_bucket(SquaringBucket &bucket, std::uint64_t first_new, std::int64_t now_ns) {
  if (bucket.resumed && !bucket.outcome) { // done after the restart: nothing to reselect
    reselect(bucket, first_new);           // also what the broker's replay showed since
  }
  const std::int64_t deadline = adapters::deadline_after(now_ns, config_.dispatch_deadline_ns);
  while (!bucket.outcome) {
    const domain::SquareOffStep next = square_off_step(first_new, bucket, now_ns);
    const bool cancelling =
        next.kind == SquareOffStepKind::cancel || next.kind == SquareOffStepKind::wait_cancels;
    if (cancelling && !bucket.deadline_ns) { // the cancel phase's, once
      bucket.deadline_ns = deadline;
    }
    if (next.kind == SquareOffStepKind::wait_cancels ||
        next.kind == SquareOffStepKind::wait_close) {
      return; // the next tick looks again
    }
    take_square_off_step(bucket, next);
    if (next.kind == SquareOffStepKind::close && bucket.close_order) { // the close's own
      bucket.deadline_ns = deadline;
    }
  }
}

domain::SquareOffStep Engine::square_off_step(std::uint64_t first_new, const SquaringBucket &bucket,
                                              std::int64_t now_ns) const {
  std::vector<domain::Order> orders;
  std::vector<domain::BrokerFilled> reported;
  std::vector<std::uint64_t> modify_unknown; // it does not block the cancel (ADR-0006 B)
  const auto add = [&](std::uint64_t id) {
    orders.push_back(orders_.at(id));
    if (modify_in(id, ActionStatus::unknown)) {
      modify_unknown.push_back(id);
    }
    if (const auto filled = reported_filled(id)) {
      reported.push_back({.engine_order_id = id, .filled = *filled});
    }
  };
  std::ranges::for_each(bucket.orders, add);
  for (auto it = orders_.lower_bound(first_new); it != orders_.end(); ++it) {
    if (bucket_of(it->second.params) == bucket.bucket) {
      add(it->first); // added during the operation, the close included (owner 2026-11-08)
    } // an order in a bucket not selected at the start is not seen by this operation
  }
  const auto found = buckets_.find(bucket.bucket);
  const bool known = found != buckets_.end();
  const bool due = bucket.deadline_ns && adapters::is_due(*bucket.deadline_ns, now_ns);
  return domain::next_square_off_step(
      {.platform_net = known ? found->second.platform_net : domain::Quantity{},
       .ambiguous = known && found->second.ambiguous,
       .orders = orders,
       .modify_unknown = modify_unknown,
       .close_key = bucket.close_key,
       .broker_filled = reported},
      {.cancel_deadline_passed = due, // read only before a close
       .close_deadline_passed = due && bucket.close_order.has_value(),
       .await_unknown_close = // sent before a restart: its answer may still come
       bucket.resumed && bucket.close_order && *bucket.close_order < first_new,
       .cancel_sent = bucket.cancel_sent,
       .close_order = bucket.close_order,
       .close_refused = bucket.close_refused});
}

void Engine::take_square_off_step(SquaringBucket &bucket, const domain::SquareOffStep &step) {
  if (step.kind == SquareOffStepKind::done) {
    bucket.outcome = step.outcome;
  } else if (step.kind == SquareOffStepKind::cancel) {
    for (const std::uint64_t id : step.cancel) {
      // Once, whatever the answer. A refusal here is NOT_CANCELLABLE (the domain plans no cancel
      // for an order not yet at the broker) or a fatal INTERNAL (IMPL-222), and a broker may
      // refuse it later: in cancel_sent (never planned again), the order is waited on.
      bucket.cancel_sent.push_back(id);
      std::ignore = cancel({.scope = std::string{kOperatorScope}, .engine_order_id = id});
    }
  } else if (step.kind == SquareOffStepKind::close) {
    if (!step.close) {
      bucket.close_refused = domain::RejectCode::internal; // a close with no size: never looped
      return;
    }
    const std::string &key = bucket.close_key;
    auto refused = std::make_shared<std::optional<domain::RejectCode>>();
    submit(
        {.scope = std::string{kOperatorScope},
         .request_key = key,
         .params = {.instrument = bucket.bucket.instrument,
                    .product = bucket.bucket.product,
                    .side = step.close->side,
                    .type = domain::OrderType::market,
                    .purpose = domain::Purpose::close,
                    .quantity = step.close->quantity,
                    .price = std::nullopt,
                    .trigger = std::nullopt}},
        [refused](const SubmitResult &result) {
          if (!result && !*refused) {
            *refused = result.error().code; // read only when replied at once
          }
        },
        false);                                              // not capped (owner 2026-11-07)
    const auto newest_first = orders_ | std::views::reverse; // the close, if sent, is the newest
    const auto sent = std::ranges::find_if(newest_first, [&](const auto &entry) {
      return entry.second.scope == kOperatorScope && entry.second.request_key.value() == key;
    });
    if (sent == newest_first.end()) {
      bucket.close_refused = refused->value_or(domain::RejectCode::internal);
    } else {
      bucket.close_order = sent->first;
    }
  }
}

OperationStep Engine::saved_step(const SquaringBucket &bucket) {
  OperationStep saved{.bucket = bucket.bucket,
                      .state = bucket.close_order ? "closing" : "cancelling",
                      .deadline_ns = bucket.deadline_ns};
  if (bucket.outcome) {
    saved.state = domain::square_off_state_name(bucket.outcome->state);
    saved.detail = domain::describe_square_off(*bucket.outcome);
    return saved;
  } // else what a resume needs (IMPL-252); the close is also found by its key
  saved.detail = bucket.cancel_sent.empty() ? "selected" : std::string{kCancelSent};
  for (const std::uint64_t id : bucket.cancel_sent) {
    saved.detail += std::format(" {}", id);
  }
  if (bucket.close_order) {
    saved.detail += std::format(", close {}", *bucket.close_order);
  }
  return saved;
}

std::vector<std::uint64_t> Engine::saved_cancels(std::string_view detail) {
  std::vector<std::uint64_t> ids;
  if (!detail.starts_with(kCancelSent)) {
    return ids;
  }
  detail.remove_prefix(kCancelSent.size());
  detail = detail.substr(0, detail.find(',')); // " 1 2" of "cancel_sent 1 2, close 3"
  for (const auto word : detail | std::views::split(' ')) {
    std::uint64_t id = 0;
    const std::string_view text(word.begin(), word.end());
    if (std::from_chars(text.data(), text.data() + text.size(), id).ec == std::errc{}) {
      ids.push_back(id);
    }
  }
  return ids;
}

store::Result<void> Engine::save_steps(std::uint64_t id, std::span<const OperationStep> steps) {
  store::Result<void> saved;
  for (const OperationStep &step : steps) {
    saved = saved.and_then([&] { return journal_->set_operation_step(id, step); });
  }
  return saved;
}

SquareOffStatus Engine::finished_square_off(const SquaringOff &squaring,
                                            const Operation &operation) {
  std::vector<domain::BucketOutcome> outcomes;
  outcomes.reserve(squaring.buckets.size());
  for (const SquaringBucket &bucket : squaring.buckets) {
    outcomes.push_back(bucket.outcome.value_or(domain::BucketOutcome{})); // all done
  }
  const domain::SquareOffReport report = domain::summarize_square_off(outcomes);
  SquareOffStatus finished{.operation = operation,
                           .state = report.complete ? OperationState::complete
                                                    : OperationState::incomplete,
                           .engine_flat = report.engine_flat};
  finished.operation.detail = report.engine_flat ? "algo_stopped engine_flat" : "algo_stopped";
  return finished;
}

} // namespace tp::engine
