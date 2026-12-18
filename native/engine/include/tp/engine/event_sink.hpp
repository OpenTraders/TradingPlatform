#pragma once

#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/journal.hpp"

#include <string_view>

namespace tp::engine {

// What the engine reports to strategies and the operator (the bus; IMPL-214 extends it). Called
// on the engine loop thread, only after the change it reports is committed (ADR-0004).
class EventSink {
public:
  EventSink(const EventSink &) = delete;
  EventSink(EventSink &&) = delete;
  EventSink &operator=(const EventSink &) = delete;
  EventSink &operator=(EventSink &&) = delete;
  virtual ~EventSink() = default;

  virtual void on_order(const domain::Order &order) = 0;
  virtual void on_fill(const domain::Order &order, const domain::Fill &fill) = 0;
  virtual void on_position(const domain::BucketKey &bucket, domain::Quantity platform_net) = 0;
  // An error event: a platform order's fill not counted, kind "fill_invalid" or "fill_conflict"
  // (domain::FillOutcome; Engine::refuse_fill), or an external fill (without our order identity)
  // that conflicts with a recorded one, "fill_conflict". Other external fills are only audited (a
  // recorded one also gets on_ambiguous).
  virtual void on_fill_error(const adapters::BrokerFill &fill, std::string_view kind) = 0;
  // A bucket became ambiguous (once per bucket: it is never cleared in Phase 2).
  virtual void on_ambiguous(const AmbiguousBucket &bucket) = 0;
  virtual void on_tick(const adapters::Tick &tick) = 0;
  virtual void on_algo_stopped(const Deployment &deployment) = 0;

protected:
  EventSink() = default;
};

} // namespace tp::engine
