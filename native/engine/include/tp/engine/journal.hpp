#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/store/db.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace tp::engine {

// The request key is taken: by `existing` (an engine order id or an action id). same_params
// compares the stored canonical request with this one (ADR-0004: same → replay, else KEY_CONFLICT).
struct DuplicateKey {
  std::uint64_t existing = 0;
  bool same_params = false;
};
using KeyedInsert = std::variant<std::uint64_t, DuplicateKey>; // the new id, or the key's owner

enum class ActionKind : std::uint8_t { modify, cancel };
enum class ActionStatus : std::uint8_t { pending, confirmed, rejected, unknown };

// A modify (keyed, new values; absent = unchanged) or a cancel (unkeyed) of one order.
struct OrderAction {
  std::uint64_t engine_order_id = 0;
  ActionKind kind = ActionKind::modify;
  std::string scope; // as the order's
  // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::optional<domain::RequestKey> request_key{}; // modify only; own namespace (ADR-0004)
  std::optional<domain::Quantity> quantity{};
  std::optional<domain::Decimal> price{};
  std::optional<domain::Decimal> trigger{};
  // NOLINTEND(readability-redundant-member-init)
  ActionStatus status = ActionStatus::pending;
  friend bool operator==(const OrderAction &, const OrderAction &) = default;
};

// One broker execution. engine_order_id is absent for a fill without our order identity (external,
// or not yet matched); broker_order_id is kept as reported.
struct FillRecord {
  std::string broker;
  std::optional<std::uint64_t> engine_order_id;
  std::optional<std::string> broker_order_id;
  domain::BucketKey bucket;
  domain::Fill fill;
  bool overfill = false; // filled exceeded the order quantity (FillOutcome::applied_overfill)
  friend bool operator==(const FillRecord &, const FillRecord &) = default;
};
// For a known (broker, fill id). duplicate: the same fill; nothing is written, the stored row is
// kept (possibly with another price or time). conflict: stored with another side, quantity,
// bucket or order (the domain's FillOutcome::conflict, across orders); nothing is written.
// attached: the stored fill had no order and now has one (same side, quantity and bucket); its
// engine_order_id (and a missing broker_order_id) is set, the id kept, and the engine then applies
// the fill to the order.
enum class FillInsert : std::uint8_t { inserted, duplicate, conflict, attached };

enum class DeploymentState : std::uint8_t { active, stopped };
enum class OperationState : std::uint8_t { running, complete, incomplete };

// One bucket's step of an operation. state is the caller's name, detail free text such as counts
// or the residual ("" is NULL); deadline_ns is absent when none applies.
struct OperationStep {
  domain::BucketKey bucket;
  std::string state;
  // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::optional<std::int64_t> deadline_ns{};
  std::string detail{};
  // NOLINTEND(readability-redundant-member-init)
  friend bool operator==(const OperationStep &, const OperationStep &) = default;
};
// An operation with its steps in the order they were first set. deployment_id "" is none.
struct Operation {
  std::uint64_t id = 0;
  std::string kind;
  // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::string deployment_id{};
  std::int64_t created_ns = 0;
  std::string detail{};
  std::vector<OperationStep> steps{};
  // NOLINTEND(readability-redundant-member-init)
  friend bool operator==(const Operation &, const Operation &) = default;
};

// Records as load_all reads them back; reject_reason "" is none.
struct OrderRecord {
  std::string account;
  domain::Order order;
  friend bool operator==(const OrderRecord &, const OrderRecord &) = default;
};
struct ActionRecord {
  std::uint64_t id = 0;
  OrderAction action;
  std::string reject_reason{}; // NOLINT(readability-redundant-member-init): see OrderAction
  friend bool operator==(const ActionRecord &, const ActionRecord &) = default;
};
struct AmbiguousBucket {
  domain::BucketKey bucket;
  std::string reason;
  std::int64_t since_ns = 0;
  friend bool operator==(const AmbiguousBucket &, const AmbiguousBucket &) = default;
};
struct Deployment { // reason "" is none
  std::string id;
  DeploymentState state = DeploymentState::active;
  std::string reason{}; // NOLINT(readability-redundant-member-init): see OrderAction
  std::int64_t updated_ns = 0;
  friend bool operator==(const Deployment &, const Deployment &) = default;
};
// What recovery starts from (ADR-0004): every record by id (buckets by account, instrument and
// product name), and only the running operation (as find_running), the one recovery resumes;
// finished ones are final reports.
struct JournalState {
  // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::vector<OrderRecord> orders{}; // fills and filled rebuilt from the fill rows
  std::vector<ActionRecord> actions{};
  std::vector<FillRecord> fills{};          // platform and external
  std::vector<AmbiguousBucket> ambiguous{}; // only the ambiguous buckets
  // The platform fills' net per bucket.
  std::map<domain::BucketKey, domain::Quantity> platform_nets{};
  std::vector<Deployment> deployments{};
  std::optional<Operation> running{};
  // NOLINTEND(readability-redundant-member-init)
  friend bool operator==(const JournalState &, const JournalState &) = default;
};

// The engine's durable record (ADR-0004) over a Db it must not outlive. Ids are AUTOINCREMENT,
// never reused, as broker tags are derived from them.
class Journal {
public:
  // Applies the schema migrations (see Db::migrate; an error is fatal) and reads db_instance_id
  // (SQLITE_CORRUPT unless six base36 characters).
  [[nodiscard]] static store::Result<Journal> open(store::Db &db);

  // Six random base36 characters, chosen when the database was created.
  [[nodiscard]] std::string_view instance_id() const noexcept { return instance_id_; }
  // "tp" + instance id + base36 engine order id (ADR-0005), stored with the order. Within Kite's
  // 20-character tag limit only while engine_order_id < 36^12.
  [[nodiscard]] std::string tag(std::uint64_t engine_order_id) const;
  // The engine order id whose tag is tag (tag(id) == tag), if any.
  [[nodiscard]] std::optional<std::uint64_t> order_id(std::string_view tag) const;

  // The Transaction the writes below need (see Db::begin).
  [[nodiscard]] store::Result<store::Transaction> begin() { return db_->begin(); }
  // Writes need the caller's open Transaction (else SQLITE_MISUSE), rolled back on any error (else
  // a tagless order). Records order (engine_order_id ignored) unless (scope, request_key) exists.
  [[nodiscard]] store::Result<KeyedInsert> insert_order_intent(std::string_view account,
                                                               const domain::Order &order);
  // The order holding (scope, key), its stored params compared with params; nullopt when the key
  // is free. Needs the caller's open Transaction, as the writes do.
  [[nodiscard]] store::Result<std::optional<DuplicateKey>>
  find_order_key(std::string_view scope, const domain::RequestKey &key,
                 const domain::OrderParams &params);
  // Writes status, broker order id, flags, revision, a non-empty reject_reason and the current
  // params.price/.trigger and resolved.quantity (updated on a confirmed modify, IMPL-234) to
  // current_price/current_trigger/resolved_quantity; not filled (its fills).
  [[nodiscard]] store::Result<void> update_order(const domain::Order &order);
  [[nodiscard]] store::Result<KeyedInsert> insert_order_action(const OrderAction &action);
  // The action holding action's (scope, request_key), compared by its order and new values, as
  // find_order_key; needs the caller's open Transaction.
  [[nodiscard]] store::Result<std::optional<DuplicateKey>>
  find_action_key(const OrderAction &action);
  [[nodiscard]] store::Result<void> update_order_action(std::uint64_t id, ActionStatus status,
                                                        std::string_view reject_reason = {});
  // Records the fill unless its (broker, broker_fill_id) is known (see FillInsert). An empty fill
  // id, or an order (to insert or attach) of another bucket or side, is SQLITE_CONSTRAINT and
  // nothing is written. The engine (IMPL-214), in one transaction: apply_fill on a copy of
  // the order; on applied/applied_overfill, insert_fill with the order and overfill from the
  // outcome, adopting the copy only on inserted/attached. On domain duplicate/conflict the journal
  // must agree (else an invariant breach: roll back); on invalid, record the fill without the
  // order. domain::Fill has no bucket, so before apply_fill the engine compares the record's bucket
  // with the order's and on a mismatch acts as on invalid; the SQLITE_CONSTRAINT here is only a
  // backstop.
  [[nodiscard]] store::Result<FillInsert> insert_fill(const FillRecord &record);

  // Marks the bucket ambiguous unless it already is: the first reason and since_ns are kept, and
  // nothing clears the flag in Phase 2 (ADR-0004). True when marked now, false when it already
  // was; an empty reason is SQLITE_CONSTRAINT.
  [[nodiscard]] store::Result<bool> set_bucket_ambiguous(const domain::BucketKey &bucket,
                                                         std::string_view reason,
                                                         std::int64_t since_ns);
  // Creates or updates the deployment; an empty reason is NULL. An empty id, or stopped with an
  // empty reason (D6), is SQLITE_CONSTRAINT. At most one deployment is active: another active one
  // makes this SQLITE_CONSTRAINT_UNIQUE (index one_active_deployment). Stopping again overwrites
  // the reason and updated_ns, and stopping an unknown id creates it, so callers (IMPL-218,
  // IMPL-236) must stop only the active deployment.
  [[nodiscard]] store::Result<void> set_deployment_state(std::string_view id, DeploymentState state,
                                                         std::string_view reason,
                                                         std::int64_t updated_ns);
  // Appends an audit event and returns its id; an empty kind is SQLITE_CONSTRAINT. Events are
  // append-only: the journal never updates or deletes one.
  [[nodiscard]] store::Result<std::uint64_t> append_event(std::int64_t at_ns, std::string_view kind,
                                                          std::string_view detail);
  // The kind and detail of every audit event of a wanted kind, in id order, in one scan; reads in
  // the caller's Transaction too.
  [[nodiscard]] store::Result<std::vector<std::pair<std::string, std::string>>>
  events_of(std::span<const std::string_view> wanted);

  // Records a running operation (kind: e.g. "square_off"; empty is SQLITE_CONSTRAINT) for the
  // deployment ("" is NULL, an unknown one SQLITE_CONSTRAINT_FOREIGNKEY) and returns its id.
  [[nodiscard]] store::Result<std::uint64_t>
  create_operation(std::string_view kind, std::string_view deployment_id, std::int64_t created_ns);
  // Sets the state and detail ("" is NULL) of running operation id; a finished or unknown one is
  // SQLITE_NOTFOUND.
  [[nodiscard]] store::Result<void> update_operation(std::uint64_t id, OperationState state,
                                                     std::string_view detail);
  // Creates or replaces the step of (operation_id, step.bucket): state, deadline_ns and detail, so
  // a step re-entered after a restart is given its fresh deadline here. An empty state is
  // SQLITE_CONSTRAINT, an unknown operation SQLITE_CONSTRAINT_FOREIGNKEY.
  [[nodiscard]] store::Result<void> set_operation_step(std::uint64_t operation_id,
                                                       const OperationStep &step);
  // The running operation with its steps, or nullopt; reads in the caller's Transaction too. More
  // than one running operation, or a bad bucket, is SQLITE_CORRUPT.
  [[nodiscard]] store::Result<std::optional<Operation>> find_running();
  // Everything recovery needs, read in the caller's Transaction too. Order params.price/.trigger
  // are the current values. SQLITE_CORRUPT, as find_running: a stored value that does not parse, a
  // quantity <= 0, a flag not 0 or 1, a negative revision, an ambiguous bucket without its reason
  // and time, a deployment without an id or (stopped) a reason, an operation of an unknown state,
  // an empty operation kind or step state, or a fill whose order is missing, of another bucket or
  // side, or would take its fill id twice or overflow filled or (in stored order) its bucket's
  // platform net.
  [[nodiscard]] store::Result<JournalState> load_all();

private:
  Journal(store::Db &db, std::string instance_id)
      : db_(&db), instance_id_(std::move(instance_id)) {}
  store::Db *db_;
  std::string instance_id_;
};

} // namespace tp::engine
