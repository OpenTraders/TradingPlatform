#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace tp::adapters {

// A recorded order intent (ADR-0004). The tag is the one the journal built and stored
// (Journal::tag); the adapter sends it unchanged (ADR-0005).
struct SubmitRequest { // NOLINT(cppcoreguidelines-pro-type-member-init): params has no default
  std::uint64_t engine_order_id = 0;
  std::string tag;
  domain::OrderParams params; // as sent
  domain::Resolved resolved;  // side and quantity to place
};

// An order's terms, as absolute values (not deltas). In a ModifyRequest, absent = unchanged and
// quantity is the new total order quantity (>= filled). In an OrderUpdate, absent = not reported or
// not applicable: the adapter maps Kite's 0 placeholders (trigger on LIMIT, price on MARKET) to
// absent.
using OrderTerms = domain::OrderTerms;

// A modify of a working order; action_id is the journal's (its order action names the order).
struct ModifyRequest {
  std::uint64_t action_id = 0;
  std::string broker_order_id;
  OrderTerms terms;
};
// A cancel of a working order; action_id as for ModifyRequest.
struct CancelRequest {
  std::uint64_t action_id = 0;
  std::string broker_order_id;
};

// Refusals (SubmitRejected, accepted == false) only on a definitive broker refusal or if nothing
// was sent; an uncertain outcome emits nothing: the dispatch deadline makes it UNKNOWN (ADR-0004).
struct SubmitAccepted {
  std::uint64_t engine_order_id = 0;
  std::string broker_order_id;
};
// A final, recorded REJECTED.
struct SubmitRejected {
  std::uint64_t engine_order_id = 0;
  std::string reason;
};

// The broker's answer; reason is empty when accepted. An accepted modify means the broker applied
// it (the adapter waits for that evidence; a Kite OMS ack alone is not enough), and IMPL-234 then
// updates the order's current terms (resolved.quantity, params.price/trigger). An accepted cancel
// is not yet CANCELLED.
struct ModifyResult {
  std::uint64_t action_id = 0;
  bool accepted = false;
  std::string reason;
};
struct CancelResult {
  std::uint64_t action_id = 0;
  bool accepted = false;
  std::string reason;
};

// Not yet matched to an order: the engine matches by broker order id or tag (IMPL-214). terms are
// the broker's current values as of provider_ns, the broker's time of the order's latest state
// change (Kite's exchange update timestamp, IST converted to UTC, maybe whole seconds). Updates may
// be late, repeated or replayed; resolving an UNKNOWN modify from them is IMPL-251's rule.
struct OrderUpdate {
  std::optional<std::string> tag;
  domain::BrokerOrderUpdate update;
  OrderTerms terms;
  std::int64_t provider_ns = 0;
};

// broker_fill_id is unique per broker (Kite's per-exchange trade ids become "NSE:<trade_id>").
// bucket.account is the fill's account: the engine audits and ignores fills of another account.
struct BrokerFill {
  std::optional<std::string> broker_order_id;
  std::optional<std::string> tag;
  domain::BucketKey bucket;
  domain::Fill fill;
};

// The broker's signed account net for a bucket. provider_ns is in Fill::provider_ns's clock: a
// position stamped T counts every fill of the bucket with provider_ns < T. An adapter whose fill
// times are coarse (e.g. whole seconds) stamps positions conservatively, rounded down the same
// way, so a position never looks newer than a fill it does not count.
struct AccountPosition {
  domain::BucketKey bucket;
  domain::Quantity net;
  std::int64_t provider_ns = 0;
};
struct Tick {
  domain::InstrumentId instrument;
  domain::Decimal last_price;
  std::int64_t provider_ns = 0;
};

using BrokerEvent = std::variant<SubmitAccepted, SubmitRejected, ModifyResult, CancelResult,
                                 OrderUpdate, BrokerFill, AccountPosition, Tick>;

// What the fake broker received. Mirrors proto FakeBrokerStatus (control.proto).
struct FakeStatus {
  std::uint64_t received_submits = 0;
  std::uint64_t received_cancels = 0;
  std::uint64_t received_modifies = 0;
};

// Asynchronous (ADR-0004): submit, modify and cancel return at once; outcomes come from poll,
// maybe never (dispatch deadline), repeated or reordered. Called only on the engine loop thread;
// an implementation may use its own threads, surfacing their arrivals on the next poll (so pending
// I/O means a short next_deadline). Methods are noexcept (a throw terminates); failures are events
// from poll. The engine does not own the adapter, which outlives it (tests reuse a fake across
// engine restarts).
class BrokerAdapter {
public:
  BrokerAdapter(const BrokerAdapter &) = delete;
  BrokerAdapter(BrokerAdapter &&) = delete;
  BrokerAdapter &operator=(const BrokerAdapter &) = delete;
  BrokerAdapter &operator=(BrokerAdapter &&) = delete;
  virtual ~BrokerAdapter() = default;

  // Stable broker name: the same across restarts and versions, distinct per broker (fake vs Kite).
  // The first half of the journal's fill key (broker, broker_fill_id); the account comes from the
  // bucket (BucketKey::account). The view lives as long as the adapter (e.g. static storage).
  [[nodiscard]] virtual std::string_view broker() const noexcept = 0;
  virtual void submit(const SubmitRequest &request) noexcept = 0;
  virtual void modify(const ModifyRequest &request) noexcept = 0;
  virtual void cancel(const CancelRequest &request) noexcept = 0;
  // Every event due by now, in broker order.
  [[nodiscard]] virtual std::vector<BrokerEvent> poll(std::int64_t now_ns) noexcept = 0;
  // Queues for poll a replay of orders, fills and the latest AccountPosition per bucket (original
  // provider_ns); called at engine start (ADR-0004 recovery). Contract: a bucket's replayed
  // AccountPosition comes after every replayed final OrderUpdate and fill of the bucket, and poll
  // returns no AccountPosition of a bucket between resync and that bucket's replay. The engine
  // forgets broker fill quantities at a restart, so an earlier position could mark a false
  // POSITION_MISMATCH.
  virtual void resync() noexcept = 0;
  // When poll next has events, if known (e.g. clock.hpp deadline_after); the engine sleeps no
  // later.
  [[nodiscard]] virtual std::optional<std::int64_t> next_deadline() const noexcept = 0;
  // nullopt for an instrument the broker does not know.
  [[nodiscard]] virtual std::optional<domain::InstrumentSpec>
  instrument_spec(const domain::InstrumentId &id) const noexcept = 0;
  // Only the fake broker has one; the engine refuses fake-only commands otherwise.
  [[nodiscard]] virtual std::optional<FakeStatus> fake_status() const noexcept {
    return std::nullopt;
  }
  [[nodiscard]] bool is_fake() const noexcept { return fake_status().has_value(); }

protected:
  BrokerAdapter() = default;
};

} // namespace tp::adapters
