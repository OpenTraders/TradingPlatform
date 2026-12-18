#pragma once

#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_cap.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/domain/square_off.hpp"
#include "tp/engine/event_sink.hpp"
#include "tp/engine/fault_hook.hpp"
#include "tp/engine/journal.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tp::engine {

struct EngineConfig {
  std::string account; // the broker account: BucketKey::account of every order
  domain::OrderCap cap;
  // A sent order with no broker answer this long after dispatch becomes UNKNOWN (D2). Must be
  // > 0, validated where the flag is parsed.
  std::int64_t dispatch_deadline_ns = 10'000'000'000;
  FaultHook *fault = nullptr; // crash tests (IMPL-216); must outlive the engine
};

inline constexpr std::string_view kOperatorScope = "operator";
// A new order from a strategy (scope: its id) or the operator (scope "operator").
struct SubmitCommand { // NOLINT(cppcoreguidelines-pro-type-member-init): params has no default
  std::string scope;
  std::string request_key; // as received; checked here
  domain::OrderParams params;
  std::string deployment_id{}; // from its Hello NOLINT(readability-redundant-member-init)
};

// Why the engine did not accept a request; message is empty or detail for a person.
struct Rejection {
  domain::RejectCode code;
  std::string message;
  friend bool operator==(const Rejection &, const Rejection &) = default;
};
using SubmitResult = std::expected<domain::Order, Rejection>;
using OrderResult = SubmitResult; // an order or a Rejection, for any order command
using SubmitReply = std::function<void(const SubmitResult &)>;
using DeploymentResult = std::expected<Deployment, Rejection>;

// A Square off as saved (ADR-0004): operation.steps has one step per bucket, its state the bucket's
// phase ("cancelling", "closing") while running, then the final state (CLOSED, SKIPPED_AMBIGUOUS,
// ...), with a detail such as "1 platform orders cancelled".
struct SquareOffStatus {
  Operation operation;
  OperationState state = OperationState::running;
  bool algo_stopped = true; // stopped first, and stays stopped until a deliberate Start
  bool engine_flat = false; // when finished: see domain::SquareOffReport
};
using SquareOffResult = std::expected<SquareOffStatus, Rejection>;

// A cancel of one platform order by its engine order id: unkeyed, idempotent (ADR-0004, ADR-0006).
struct CancelCommand {
  std::string scope; // a strategy's id, or kOperatorScope (Square off)
  std::uint64_t engine_order_id = 0;
  std::string deployment_id{}; // from its Hello NOLINT(readability-redundant-member-init)
};

// A keyed modify of one platform order (ADR-0004, ADR-0006); an absent value stays unchanged.
struct ModifyCommand {
  std::string scope; // a strategy's id, or kOperatorScope; the request key's namespace
  std::string request_key;
  std::uint64_t engine_order_id = 0;
  // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::optional<domain::Quantity> quantity{}; // the new total quantity, fills included
  std::optional<domain::Decimal> price{};
  std::optional<domain::Decimal> trigger{};
  std::string deployment_id{}; // from its Hello
  // NOLINTEND(readability-redundant-member-init)
};
// The order as it is now, next to that request key's own action (ADR-0006).
struct Modified {
  domain::Order order;
  ActionRecord action;
};
using ModifyReply = std::expected<Modified, Rejection>;

// The authoritative loop's state (ADR-0004). Everything runs on the loop thread; the journal,
// adapter, clock and sink must outlive the engine.
class Engine {
public:
  // Recovers from load_all (ADR-0004), then calls adapter.resync(). Platform nets come from the
  // platform's fills, overfills included (external fills move only the broker's); ambiguity flags,
  // the running operation and every deployment are restored; the broker
  // net starts unknown. In one transaction, with an audit event each: PENDING_SUBMIT becomes
  // UNKNOWN (it may have been sent), and as no dispatch deadline is stored, a pending cancel is
  // unconfirmed at once (cancel_unconfirmed) and a pending modify action UNKNOWN; a cancel action
  // stays pending (UNKNOWN is for modify only, D2) for evidence to end, unless its order is final
  // (ended then, see close_cancel). The conflicts audited before are recovered, so none is audited
  // again (see tick). A journal error, or a net that overflows (SQLITE_CORRUPT), fails it.
  // A running Square off resumes at the next tick from its steps, with a fresh deadline; see
  // resume_square_off and reselect.
  [[nodiscard]] static store::Result<Engine> open(EngineConfig config, Journal &journal,
                                                  adapters::BrokerAdapter &adapter,
                                                  adapters::Clock &clock, EventSink &sink);

  // Checks the request key's format first. A taken (scope, key) is then replied at once, before
  // any check: its order as it is now (any status) when params are the same as stored, else
  // KEY_CONFLICT; nothing is written or sent. Then checks, in order: for a strategy order, gate
  // (Start); known instrument and validate() (INVALID_ARGUMENT); check_purpose, in an ambiguous
  // bucket with its fresh broker net and resting exits (Q4); the resolved quantity is whole lots
  // (INVALID_ARGUMENT); check_cap with the last tick. A refusal is replied at once and records
  // nothing. Otherwise the PENDING_SUBMIT intent and an audit event are committed, then the adapter
  // is called. The reply then waits for the broker's answer (tick): the order WORKING, or REJECTED
  // with the broker's reason; or UNKNOWN at the dispatch deadline.
  void submit(const SubmitCommand &command, SubmitReply reply);
  // Drains the adapter's events due by now_ns. A Tick sets the instrument's last price unless
  // older (provider_ns) than the kept one, then on_tick for every tick. SubmitAccepted and
  // SubmitRejected are applied as a WORKING or REJECTED update, and an OrderUpdate as reported,
  // matched by its tag, else by broker order id (see match); its terms may end the order's open
  // (pending or UNKNOWN) modify, applied or not (see modify). apply_update moves only forward, so a
  // final order never changes and a late or replayed update is ignored; an applied one is committed
  // with an audit event, then a waiting reply gets the order once it has left PENDING_SUBMIT, then
  // on_order. A conflicting one (another broker order id than the order's, one another order has,
  // or another final status) changes nothing and is recorded as an "order_update_conflict" audit
  // event (its tag, status, broker order id, filled quantity and reason). Like a "fill_conflict"
  // (on_fill), a conflict is audited on first sight only, also across a restart: the same report
  // again adds nothing, another one is audited, and one whose audit failed is audited when
  // delivered again. If a commit fails, the order is unchanged and the reply gets INTERNAL. An
  // event for an order the engine does not have is ignored; an empty broker reason is none. A
  // BrokerFill goes to on_fill, an AccountPosition to on_position. Then every sent order still
  // unanswered at its dispatch deadline (clock time at submit + dispatch_deadline_ns; due at
  // now_ns) is committed UNKNOWN with an audit event and replied, then on_order; it is never
  // resent, and a later answer still applies. If that commit fails, it stays PENDING_SUBMIT; the
  // reply gets INTERNAL. Then marks cancels unconfirmed at their deadline (see cancel), and pending
  // modifies UNKNOWN at theirs (see modify), then takes a running Square off as far as it goes (see
  // square_off).
  void tick(std::int64_t now_ns);
  // The earliest time tick must run at for a deadline of its own: an unanswered submit's, a
  // cancel's not yet unconfirmed, a pending modify's, or a running Square off bucket's phase;
  // nullopt if none. The run loop (IMPL-253) also wakes at the adapter's next_deadline.
  [[nodiscard]] std::optional<std::int64_t> next_deadline() const;
  // Returns at once. For a strategy, gate first (Start). An order not kept, or another strategy's,
  // is UNKNOWN_ORDER. A final order, or one with cancel_pending, is returned unchanged (nothing
  // sent again). PENDING_SUBMIT, UNKNOWN and an order with no broker order id yet are
  // NOT_CANCELLABLE, then one whose modify is PENDING (not UNKNOWN) ACTION_PENDING (ADR-0006 B).
  // Otherwise a pending cancel action and cancel_pending are committed with a "cancel_requested"
  // audit event, the adapter is called once, then on_order; the order with cancel_pending is
  // returned. A commit failure is INTERNAL and sends nothing. If the order is not final at the
  // deadline (clock time at cancel + dispatch_deadline_ns), it gets cancel_unconfirmed and is never
  // resent. Its final status (an update or a fill) ends the action: CANCELLED confirmed, else
  // rejected with the status. An accepted answer is only audited; a refused one clears both flags.
  [[nodiscard]] OrderResult cancel(const CancelCommand &command);
  // Returns at once. Checks, in order: the request key's format, and at least one new value
  // (INVALID_ARGUMENT); a taken (scope, key) is then replied before any other check: its action
  // (any status) and its order as it is now when the order and new values are the same as stored,
  // else KEY_CONFLICT. Then, as for cancel, gate and UNKNOWN_ORDER; a final order or one the broker
  // does not know (see cancel) NOT_MODIFIABLE; an order with cancel_pending or modify_pending
  // ACTION_PENDING; a new quantity below the filled one, or new terms that fail validate()
  // (INVALID_ARGUMENT); check_purpose on what is left (new quantity less filled, if any) against
  // the platform net, in an ambiguous bucket with its broker net and the other resting exits (Q4);
  // check_cap on the new terms and quantity. A refusal records nothing.
  // Otherwise the pending action and modify_pending are committed with a "modify_requested" audit
  // event, the adapter is called once, then on_order. A pending action takes the broker's first
  // ModifyResult: accepted (applied at the broker) sets the order's current quantity (resolved),
  // price and trigger, confirmed; refused keeps them, rejected with its reason. Either clears
  // modify_pending with a "modify_confirmed" or "modify_rejected" audit event, then on_order.
  // Unanswered at its deadline (clock time at modify + dispatch_deadline_ns), the action is
  // committed UNKNOWN with a "modify_unknown" audit event and never resent; the order keeps its
  // confirmed terms and modify_pending. An UNKNOWN modify still takes a later ModifyResult. A
  // pending or UNKNOWN one also ends on an OrderUpdate showing it applied, or a final one showing
  // it not, or rejected "order_update_conflict" on a final order's conflicting report. Until the
  // broker answers, the order may fill up to the larger of its old and new quantity, and counts
  // that much as a resting exit.
  [[nodiscard]] ModifyReply modify(const ModifyCommand &command);

  // Controls (D6; ADR-0004, ADR-0007). Start makes deployment_id ACTIVE, committed with an
  // "algo_started" audit event; its strategy orders are accepted from then on. Starting the ACTIVE
  // one returns it unchanged; starting a STOPPED one is the deliberate restart. Refused: a bad id
  // INVALID_ARGUMENT, another one ACTIVE DEPLOYMENT_ACTIVE, a running operation SQUARE_OFF_RUNNING.
  [[nodiscard]] DeploymentResult start(std::string_view deployment_id);
  // Stop algo: deployment_id ("" is the ACTIVE one) becomes STOPPED, reason OPERATOR_STOP,
  // committed with an "algo_stopped" audit event, then on_algo_stopped. It cancels and closes
  // nothing; its strategy orders get ALGO_STOPPED, after a restart too, until a Start. Idempotent:
  // a STOPPED one is returned unchanged, with no event. Never started (or "" with none ACTIVE):
  // NOT_STARTED; a bad id INVALID_ARGUMENT.
  [[nodiscard]] DeploymentResult stop_algo(std::string_view deployment_id = {});
  // Square off + stop (D6, ADR-0004). While one is running, returns its status and starts nothing.
  // Else, in one transaction, stops the ACTIVE deployment (reason SQUARE_OFF; deployment_id "" if
  // none was ACTIVE) and records a running operation with a step ("cancelling", "selected") for
  // each bucket the platform has a position or an order not settled in: never a manual-only one.
  // Each bucket then follows domain::next_square_off_step, on this call and each tick: its platform
  // orders, also those sent into it during the operation, are cancelled; in a clear bucket one
  // MARKET close is then sent for the platform net left, never capped (owner 2026-11-07); an
  // ambiguous bucket gets no close (Q5). Each phase has a deadline (dispatch_deadline_ns), saved
  // with the step: the cancels' from the first cancel or wait, then the close's from its send; a
  // phase still waiting at it ends the bucket (IMPL-252). When every bucket is done, the operation
  // ends complete or incomplete.
  [[nodiscard]] SquareOffResult square_off();
  // A strategy's Hello: nullopt for the ACTIVE deployment, else NOT_STARTED.
  [[nodiscard]] std::optional<Rejection> admit(std::string_view deployment_id) const;

private:
  friend struct EngineTestAccess;
  Engine(EngineConfig config, Journal &journal, adapters::BrokerAdapter &adapter,
         adapters::Clock &clock, EventSink &sink);
  [[nodiscard]] store::Result<void> recover();
  // Keeps state's orders, marking what was in flight (see open).
  [[nodiscard]] store::Result<void> recover_orders(JournalState &state);
  // Keeps a modify action for its key; a pending one becomes UNKNOWN, and an UNKNOWN one of an
  // order with modify_pending is its open modify (modifying_, modify_quantity).
  [[nodiscard]] store::Result<void> recover_modify(const ActionRecord &action);
  // capped false: a Square off close, which check_cap does not apply to (owner 2026-11-07).
  void submit(const SubmitCommand &command, SubmitReply reply, bool capped);
  [[nodiscard]] SubmitResult check(const SubmitCommand &command, domain::RequestKey key,
                                   bool capped) const;
  // The Start gate of submit, for strategy orders only: ALGO_STOPPED when their deployment is
  // STOPPED, else NOT_STARTED unless it is ACTIVE.
  [[nodiscard]] std::optional<Rejection> gate(std::string_view scope,
                                              const std::string &deployment_id) const;
  // cancel's and modify's lookup: gate, then the kept order of engine_order_id if scope may act on
  // it (operator: any order), else UNKNOWN_ORDER.
  [[nodiscard]] std::expected<domain::Order *, Rejection>
  owned(std::string_view scope, const std::string &deployment_id, std::uint64_t engine_order_id);
  // The ACTIVE deployment (at most one), else deployments_.end().
  [[nodiscard]] std::map<std::string, Deployment, std::less<>>::const_iterator active() const;
  static std::unexpected<Rejection> refuse(domain::RejectCode code, std::string message = {});
  // Commits deployment (updated_ns: now) with an audit event of kind (detail: its id), then keeps
  // it, then on_algo_stopped if it is STOPPED; a commit failure is INTERNAL.
  [[nodiscard]] DeploymentResult save(Deployment deployment, std::string_view kind);
  // save's writes, in the caller's open transaction; keep once committed.
  [[nodiscard]] store::Result<void> record(Deployment &deployment, std::string_view kind);
  void keep(const Deployment &deployment); // in memory, then on_algo_stopped if it is STOPPED
  // In the caller's Transaction: each of steps as operation id's.
  [[nodiscard]] store::Result<void> save_steps(std::uint64_t id,
                                               std::span<const OperationStep> steps);
  // The reply to a taken key (see submit).
  [[nodiscard]] SubmitResult replay(const DuplicateKey &held) const;
  void expire_dispatches(std::int64_t now_ns);
  void expire_cancels(std::int64_t now_ns);
  void expire_modifies(std::int64_t now_ns); // a pending modify due by now_ns: UNKNOWN
  void on_cancel(const adapters::CancelResult &result);
  // modify's checks of the new terms of order (found, modifiable, no action pending).
  [[nodiscard]] std::optional<Rejection> check_modify(const domain::Order &order,
                                                      const OrderAction &action) const;
  void on_modify(const adapters::ModifyResult &result);
  // In the caller's Transaction: the action's final status with an audit event of kind (detail:
  // action id, then reason if any).
  [[nodiscard]] store::Result<void> end_action(std::uint64_t action_id, std::string_view kind,
                                               ActionStatus status, std::string_view reason = {});
  // In the caller's Transaction: ends a final order's open cancel, if any (see cancel).
  [[nodiscard]] store::Result<void> close_cancel(const domain::Order &order);
  void forget_cancel(const domain::Order &order) { // a final one's, once close_cancel committed
    if (domain::is_terminal(order.status)) {
      cancels_.erase(order.engine_order_id);
    }
  }
  void hit(FaultPoint point, bool when = true) const {
    if (when && config_.fault != nullptr) {
      config_.fault->hit(point);
    }
  }
  // Commits the intent (setting its engine_order_id) and its audit event in tx.
  [[nodiscard]] store::Result<KeyedInsert> record(domain::Order &order, store::Transaction tx);
  // The order an event names: by its tag (ours, of a kept order), else by its broker order id.
  [[nodiscard]] std::optional<std::uint64_t> match(const std::optional<std::string> &tag,
                                                   std::string_view broker_order_id) const;
  // Whether a kept order other than engine_order_id holds broker_order_id (none if empty).
  [[nodiscard]] bool claimed_by_other(std::uint64_t engine_order_id,
                                      std::string_view broker_order_id) const;
  // reported: an OrderUpdate's terms, which may end the order's open modify (shown_modify).
  void on_update(std::uint64_t engine_order_id, const domain::BrokerOrderUpdate &update,
                 const adapters::OrderUpdate *reported = nullptr);
  struct ShownModify {
    std::uint64_t action_id = 0;
    bool applied = false;
    domain::OrderTerms terms;  // its new values
    std::string reason;        // not applied: the reported (final) status
    bool overfill = false;     // the verdict leaves filled above the order's quantity
    std::int64_t shown_ns = 0; // the report's provider_ns
  };
  // The order's open modify, if any, with no verdict yet.
  [[nodiscard]] std::optional<ShownModify> open_modify(std::uint64_t engine_order_id) const;
  // The order's open modify if reported shows it applied or not (domain::modify_shown); none from
  // a report older (provider_ns) than one seen before since the start, which may show old terms.
  // A live one counts only past the confirmed terms' barrier (domain::live_report_counts).
  [[nodiscard]] std::optional<ShownModify> shown_modify(const domain::Order &order,
                                                        const adapters::OrderUpdate &reported);
  // A final kept order's open modify, ended rejected on a conflicting report: order is set to kept
  // with it ended (domain::apply_modify), as no report can show it now.
  [[nodiscard]] std::optional<ShownModify> conflicted(domain::Order &order,
                                                      const domain::Order &kept) const;
  // In the caller's Transaction: ends the modify action_id confirmed, or rejected with reason.
  [[nodiscard]] store::Result<void> end_modify(std::uint64_t action_id, bool applied,
                                               std::string_view reason);
  // shown_ns: the report that confirmed it, if any (see ReportsSeen).
  void close_modify(std::uint64_t action_id, bool applied, std::string_view reason,
                    std::int64_t shown_ns = 0);
  void forget_reports(const domain::Order &order); // final, no open modify: none kept
  // In the caller's Transaction: ends shown's modify, if any, then marks an overfill OVERFILL.
  [[nodiscard]] store::Result<std::optional<AmbiguousBucket>>
  end_shown(const std::optional<ShownModify> &shown, const domain::Order &order);
  // In the caller's Transaction: order as on_update applied it (was: before), applied: its status.
  [[nodiscard]] store::Result<void> write_update(const domain::Order &order,
                                                 const domain::Order &was, bool applied);
  void audit_conflict(std::uint64_t engine_order_id, const domain::BrokerOrderUpdate &update);
  void on_fill(const adapters::BrokerFill &reported);
  // How refuse_fill records a fill that counts for no order.
  enum class Refusal : std::uint8_t {
    invalid,  // a platform order's fill it does not count: recorded without the order
    conflict, // a repeat with another quantity or side: not recorded
    external, // without our order identity: recorded without an order
  };
  void refuse_fill(const adapters::BrokerFill &reported, Refusal refusal, std::string_view what);
  // Only when, in the caller's Transaction: marks bucket ambiguous for reason with a
  // "bucket_ambiguous" audit event unless it already is (the first reason kept); a new mark for
  // adopt. One the journal had but memory had not is adopted in memory at once, silently.
  [[nodiscard]] store::Result<std::optional<AmbiguousBucket>>
  mark_ambiguous(bool when, const domain::BucketKey &bucket, std::string_view reason);
  void adopt(const std::optional<AmbiguousBucket> &mark); // in memory, then on_ambiguous
  void on_position(const adapters::AccountPosition &position);
  // The POSITION_MISMATCH rule (D5), on the bucket's fresh broker net; see on_position.
  void check_position(const domain::BucketKey &bucket);
  // The bucket's latest broker net if reported after its last recorded fill, ours or not
  // (provider_ns).
  [[nodiscard]] std::optional<domain::Quantity>
  fresh_broker_net(const domain::BucketKey &bucket) const;
  // Resting exits (Q4): domain::left of the bucket's non-final platform orders on side but except
  // (an order being modified is not counted against itself); nullopt on overflow.
  [[nodiscard]] std::optional<domain::Quantity>
  resting(const domain::BucketKey &bucket, domain::Side side, std::uint64_t except = 0) const;
  // The bucket's view for check_purpose; in an ambiguous one with its fresh broker net and resting
  // exits on side but except; INTERNAL if they overflow.
  [[nodiscard]] std::expected<domain::BucketView, Rejection>
  view_of(const domain::BucketKey &bucket, domain::Side side, std::uint64_t except = 0) const;
  [[nodiscard]] domain::BucketKey bucket_of(const domain::OrderParams &params) const;
  // Whether every platform order in bucket is final with all its fills: as many as its quantity
  // if FILLED, and at least its last final update's cumulative filled quantity (D5).
  [[nodiscard]] bool settled(const domain::BucketKey &bucket) const;
  [[nodiscard]] std::optional<domain::Quantity> reported_filled(std::uint64_t id) const;
  // Gives a waiting submit its reply once the order has left PENDING_SUBMIT (broker evidence), so
  // pending_ holds only PENDING_SUBMIT orders.
  void answer(const domain::Order &order);
  // Commits an audit event on its own, true if committed; a failure leaves out only the event
  // (IMPL-222: fatal).
  bool audit(std::string_view kind, std::string_view detail);
  // The audit event kinds of conflicts, each audited on first sight only (conflicts_).
  static constexpr std::string_view kOrderUpdateConflict = "order_update_conflict";
  static constexpr std::string_view kFillConflict = "fill_conflict";
  static constexpr std::array<std::string_view, 2> kConflictKinds{kOrderUpdateConflict,
                                                                  kFillConflict};
  [[nodiscard]] static std::string conflict_key(std::string_view kind, std::string_view detail) {
    return std::string{kind} + ' ' + std::string{detail}; // its key in conflicts_
  }
  // In the caller's Transaction: the order's row and an audit event of kind.
  [[nodiscard]] store::Result<void> write(const domain::Order &order, std::string_view kind,
                                          std::string_view detail = {}); // the event's, if any
  // In the caller's Transaction: an audit event of kind.
  [[nodiscard]] store::Result<void> event(std::string_view kind, std::string_view detail);

  EngineConfig config_;
  Journal *journal_;
  adapters::BrokerAdapter *adapter_;
  adapters::Clock *clock_;
  EventSink *sink_;
  std::map<std::string, Deployment, std::less<>> deployments_; // by id, as recorded
  std::optional<Operation> running_;                           // to resume (IMPL-252)
  // The running Square off's progress in one bucket (domain::SquareOffProgress), in memory.
  struct SquaringBucket {
    domain::BucketKey bucket;
    std::string close_key;             // sq:<op>:<i>, i its 1-based index in SquaringOff::buckets
    std::vector<std::uint64_t> orders; // selected at the start; later ones are added by id
    // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
    std::vector<std::uint64_t> cancel_sent{};
    std::optional<std::uint64_t> close_order{};
    std::optional<domain::RejectCode> close_refused{};
    std::optional<std::int64_t> deadline_ns{};      // the phase's deadline (see square_off)
    std::optional<domain::BucketOutcome> outcome{}; // done
    bool recorded = false; // done before a restart: its step is kept as recorded
    bool resumed = false;  // not done before a restart: its orders are reselected
    // NOLINTEND(readability-redundant-member-init)
  };
  struct SquaringOff {
    std::uint64_t first_new = 0; // orders from this id on were added during the operation
    std::vector<SquaringBucket> buckets;
  };
  std::optional<SquaringOff> squaring_;     // the running_ operation's (resumed after a restart)
  std::optional<SquareOffStatus> finished_; // the last finished Square off's
  // After a restart, rebuilds squaring_ for a running Square off from its steps (see open): each
  // bucket's close is found by its key (never sent twice), its cancels from its step; a bucket not
  // done gets a fresh deadline from now, one done keeps its step.
  void resume_square_off();
  // Adds to a resumed bucket's orders those before first_new sent a cancel, its close (close_order;
  // an UNKNOWN one waits until the deadline), and those not settled now, as the broker's replay may
  // show fills missing; called at each step.
  void reselect(SquaringBucket &bucket, std::uint64_t first_new) const;
  // Takes every bucket of the running Square off as far as it goes at now_ns (see square_off).
  void advance_square_off(std::int64_t now_ns);
  // One bucket's steps until it waits or is done.
  void advance_bucket(SquaringBucket &bucket, std::uint64_t first_new, std::int64_t now_ns);
  [[nodiscard]] domain::SquareOffStep
  square_off_step(std::uint64_t first_new, const SquaringBucket &bucket, std::int64_t now_ns) const;
  void take_square_off_step(SquaringBucket &bucket, const domain::SquareOffStep &step);
  [[nodiscard]] static OperationStep saved_step(const SquaringBucket &bucket); // as journaled
  // A running step's cancel_sent ids, read back from its detail.
  [[nodiscard]] static std::vector<std::uint64_t> saved_cancels(std::string_view detail);
  // The finished status of operation, every bucket of squaring done (its steps: the caller's).
  [[nodiscard]] static SquareOffStatus finished_square_off(const SquaringOff &squaring,
                                                           const Operation &operation);
  // Platform positions and ambiguity marks (recovered). broker_net and resting_opposite are unset
  // here: submit takes fresh_broker_net and resting.
  std::map<domain::BucketKey, domain::BucketView> buckets_;
  // provider_ns of a bucket's latest broker position and last recorded fill (ours or not)
  struct Reported {
    std::optional<domain::Quantity> net; // that position's, in memory only (D2)
    std::int64_t position_ns = std::numeric_limits<std::int64_t>::min();
    std::int64_t fill_ns = std::numeric_limits<std::int64_t>::min(); // recovered
  };
  std::map<domain::BucketKey, Reported> reported_;
  // The broker's cumulative filled quantity in an order's latest final update, in memory only:
  // resync replays the updates (an order without one counts as having all its fills).
  std::map<std::uint64_t, domain::Quantity> broker_filled_;
  struct LastTick {
    domain::Decimal price;
    std::int64_t provider_ns = 0;
  };
  std::map<domain::InstrumentId, LastTick> last_tick_;
  std::set<std::string, std::less<>>
      conflicts_; // audited conflicts (conflict_key()), recovered too
  std::map<std::uint64_t, domain::Order> orders_; // every recorded order, by engine order id
  struct Pending {
    SubmitReply reply;
    std::int64_t deadline_ns = 0; // dispatch deadline
  };
  std::map<std::uint64_t, Pending> pending_; // PENDING_SUBMIT orders' replies, by engine order id
  struct OpenCancel {
    std::uint64_t action_id = 0;
    std::int64_t deadline_ns = 0; // the dispatch deadline
    bool accepted = false;        // a CancelResult accepted it: later answers are ignored
  };
  // Cancels with no final action, by engine order id.
  std::map<std::uint64_t, OpenCancel> cancels_;
  std::map<std::uint64_t, ActionRecord> modifies_; // every modify action, by id (recovered too)
  // The pending or UNKNOWN modify of an order with modify_pending, by order id.
  struct OpenModify {
    std::uint64_t action_id = 0;
    std::optional<std::int64_t> deadline_ns = std::nullopt; // the dispatch deadline while pending
  };
  std::map<std::uint64_t, OpenModify> modifying_;
  // An order's OrderUpdates seen, in memory only (see shown_modify).
  struct ReportsSeen {
    std::int64_t latest_ns = 0; // the latest provider_ns
    bool guarded = false;       // a modify was confirmed, or one was open at the restart
    std::optional<std::int64_t> barrier_ns; // since then, the latest showing the confirmed terms
  };
  std::map<std::uint64_t, ReportsSeen> reports_;
  // Whether the order's modify is in status (see modifying_).
  [[nodiscard]] bool modify_in(std::uint64_t engine_order_id, ActionStatus status) const;
};

} // namespace tp::engine
