#include "tp/engine/journal.hpp"

#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace tp::engine {
namespace {

// Schema v1: every table of Phase 2. Enums are stored as their to_string names, decimals in
// canonical text, quantities as int64 units, times as *_ns since the Unix epoch.
constexpr std::string_view schema_v1 = R"sql(
CREATE TABLE meta (id INTEGER PRIMARY KEY CHECK (id = 1), db_instance_id TEXT NOT NULL) STRICT;
INSERT INTO meta SELECT 1, group_concat(substr('0123456789abcdefghijklmnopqrstuvwxyz',
  1 + abs(random() % 36), 1), '') FROM (VALUES (1), (2), (3), (4), (5), (6));
CREATE TABLE orders (
  id INTEGER PRIMARY KEY AUTOINCREMENT, scope TEXT NOT NULL, request_key TEXT NOT NULL,
  params TEXT NOT NULL, tag TEXT UNIQUE, account TEXT NOT NULL, instrument TEXT NOT NULL,
  product TEXT NOT NULL CHECK (product IN ('intraday', 'delivery', 'normal')),
  side TEXT NOT NULL CHECK (side IN ('buy', 'sell')),
  order_type TEXT NOT NULL CHECK (order_type IN ('market', 'limit', 'sl', 'sl_m')),
  purpose TEXT NOT NULL CHECK (purpose IN ('order', 'close', 'stoploss', 'target')),
  quantity INTEGER CHECK (quantity > 0), price TEXT, trigger_price TEXT, -- as sent; NULL is absent
  -- The working values: current_* change with resolved_quantity when a modify is confirmed.
  resolved_quantity INTEGER NOT NULL CHECK (resolved_quantity > 0), current_price TEXT,
  current_trigger TEXT, status TEXT NOT NULL CHECK (status IN ('pending_submit', 'working',
    'partially_filled', 'filled', 'rejected', 'cancelled', 'expired', 'unknown')),
  broker_order_id TEXT, reject_reason TEXT, cancel_pending INTEGER NOT NULL,
  cancel_unconfirmed INTEGER NOT NULL, modify_pending INTEGER NOT NULL,
  revision INTEGER NOT NULL CHECK (revision >= 0), UNIQUE (scope, request_key),
  CHECK (cancel_pending IN (0, 1) AND cancel_unconfirmed IN (0, 1) AND modify_pending IN (0, 1))
) STRICT;
CREATE TABLE order_actions (
  id INTEGER PRIMARY KEY AUTOINCREMENT, scope TEXT NOT NULL, request_key TEXT, params TEXT NOT NULL,
  engine_order_id INTEGER NOT NULL REFERENCES orders (id),
  kind TEXT NOT NULL CHECK (kind IN ('modify', 'cancel')), quantity INTEGER CHECK (quantity > 0),
  price TEXT, trigger_price TEXT,
  status TEXT NOT NULL CHECK (status IN ('pending', 'confirmed', 'rejected', 'unknown')),
  reject_reason TEXT, CHECK ((kind = 'modify') = (request_key IS NOT NULL)),
  UNIQUE (scope, request_key)) STRICT;
CREATE INDEX order_actions_by_order ON order_actions (engine_order_id);
CREATE TABLE fills (
  id INTEGER PRIMARY KEY AUTOINCREMENT, broker TEXT NOT NULL, broker_fill_id TEXT NOT NULL,
  engine_order_id INTEGER REFERENCES orders (id), -- NULL: external, or not yet matched
  broker_order_id TEXT, -- as reported, to audit or reattach an unmatched fill
  side TEXT NOT NULL CHECK (side IN ('buy', 'sell')),
  quantity INTEGER NOT NULL CHECK (quantity > 0), account TEXT NOT NULL, instrument TEXT NOT NULL,
  product TEXT NOT NULL CHECK (product IN ('intraday', 'delivery', 'normal')),
  price TEXT NOT NULL, provider_ns INTEGER NOT NULL,
  overfill INTEGER NOT NULL CHECK (overfill IN (0, 1)), UNIQUE (broker, broker_fill_id)) STRICT;
CREATE INDEX fills_by_order ON fills (engine_order_id);
CREATE TABLE buckets (
  account TEXT NOT NULL, instrument TEXT NOT NULL, product TEXT NOT NULL,
  ambiguous INTEGER NOT NULL CHECK (ambiguous IN (0, 1)), reason TEXT, since_ns INTEGER,
  PRIMARY KEY (account, instrument, product)) STRICT;
CREATE TABLE deployments (
  id TEXT PRIMARY KEY, state TEXT NOT NULL CHECK (state IN ('active', 'stopped')), reason TEXT,
  updated_ns INTEGER NOT NULL) STRICT;
CREATE UNIQUE INDEX one_active_deployment ON deployments (state) WHERE state = 'active';
CREATE TABLE operations (
  id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, state TEXT NOT NULL,
  deployment_id TEXT REFERENCES deployments (id), created_ns INTEGER NOT NULL, detail TEXT) STRICT;
CREATE TABLE operation_steps (
  id INTEGER PRIMARY KEY AUTOINCREMENT, operation_id INTEGER NOT NULL REFERENCES operations (id),
  account TEXT NOT NULL, instrument TEXT NOT NULL, product TEXT NOT NULL, state TEXT NOT NULL,
  deadline_ns INTEGER, detail TEXT, UNIQUE (operation_id, account, instrument, product)) STRICT;
CREATE TABLE events (
  id INTEGER PRIMARY KEY AUTOINCREMENT, at_ns INTEGER NOT NULL, kind TEXT NOT NULL,
  detail TEXT NOT NULL) STRICT;
)sql";
constexpr std::array migrations{schema_v1};
constexpr std::string_view base36 = "0123456789abcdefghijklmnopqrstuvwxyz";

constexpr std::array<std::string_view, 2> kinds{"modify", "cancel"}; // indexed by the enums
constexpr std::array<std::string_view, 4> statuses{"pending", "confirmed", "rejected", "unknown"};
[[nodiscard]] constexpr auto at(const auto &a, auto e) { return a.at(std::to_underlying(e)); }
static_assert(at(kinds, ActionKind::cancel) == "cancel"); // the names follow the enum order
static_assert(at(statuses, ActionStatus::pending) == "pending" &&
              at(statuses, ActionStatus::confirmed) == "confirmed" &&
              at(statuses, ActionStatus::rejected) == "rejected");
constexpr std::array<std::string_view, 2> deployment_states{"active", "stopped"};
static_assert(at(deployment_states, DeploymentState::stopped) == "stopped");
constexpr std::array<std::string_view, 3> operation_states{"running", "complete", "incomplete"};
static_assert(at(operation_states, OperationState::running) == "running" &&
              at(operation_states, OperationState::complete) == "complete");
using store::Db, store::DbError, store::Result, store::Statement;
using Value = std::variant<std::nullptr_t, std::int64_t, std::string>; // nullptr is NULL

[[nodiscard]] DbError error(int code, std::string message) {
  return {.kind = store::DbErrorKind::sqlite, .code = code, .message = std::move(message)};
}

[[nodiscard]] Value id_value(std::uint64_t id) { return static_cast<std::int64_t>(id); }
[[nodiscard]] Value flag(bool set) { return std::int64_t{set ? 1 : 0}; }
[[nodiscard]] Value name(std::string_view text) { return std::string{text}; }
[[nodiscard]] Value text_or_null(std::string_view s) { return s.empty() ? Value{} : name(s); }
[[nodiscard]] Value value(domain::Quantity q) { return q.units(); }
[[nodiscard]] Value value(const domain::Decimal &d) { return d.to_string(); }
[[nodiscard]] Value value(const auto &v) { return v ? value(*v) : Value{}; } // nullopt is NULL

[[nodiscard]] std::vector<Value> row(auto &&...values) { // to bind to ?1, ?2, ...
  return {Value{std::forward<decltype(values)>(values)}...};
}

// The canonical request (ADR-0004, ADR-0006): fields joined by ';', which no field can contain,
// absent fields empty, decimals in canonical form. Stored with the key, compared byte for byte.
[[nodiscard]] std::string canonical(std::span<const Value> fields) {
  std::string out;
  for (std::string_view sep; const Value &field : fields) {
    out += std::exchange(sep, ";");
    if (const auto *number = std::get_if<std::int64_t>(&field)) {
      out += std::to_string(*number);
    } else if (const auto *text = std::get_if<std::string>(&field)) {
      out += *text;
    }
  }
  return out;
}

// Inside the caller's Transaction (see Journal), binds values to ?1, ?2, ... and steps once: the
// statement at its first row, or nullopt when there is none (then finalized, so a write is done).
[[nodiscard]] Result<std::optional<Statement>> step(Db &db, std::string_view sql,
                                                    std::span<const Value> values) {
  if (db.autocommit()) {
    return std::unexpected(error(SQLITE_MISUSE, "journal write outside a transaction"));
  }
  return db.prepare(sql).and_then([&](Statement &&stmt) -> Result<std::optional<Statement>> {
    for (int index = 1; const Value &v : values) { // a parameter left unbound is NULL
      Result<void> bound;
      if (const auto *number = std::get_if<std::int64_t>(&v)) {
        bound = stmt.bind(index, *number);
      } else if (const auto *text = std::get_if<std::string>(&v)) {
        bound = stmt.bind(index, std::string_view{*text});
      }
      if (!bound) {
        return std::unexpected(std::move(bound.error()));
      }
      ++index;
    }
    return stmt.step().transform(
        [&](bool row) { return row ? std::optional{std::move(stmt)} : std::nullopt; });
  });
}

// An UPDATE ... RETURNING id that must change exactly the row named by values[0].
[[nodiscard]] Result<void> update_one(Db &db, std::string_view sql, std::span<const Value> values) {
  return step(db, sql, values).and_then([&](const std::optional<Statement> &row) -> Result<void> {
    if (!row) {
      return std::unexpected(
          error(SQLITE_NOTFOUND, "no row " + std::to_string(std::get<std::int64_t>(values[0]))));
    }
    return {};
  });
}

// The holder of the key in table, or nullopt. values are scope, request_key and params.
[[nodiscard]] Result<std::optional<DuplicateKey>> find_keyed(Db &db, std::string_view table,
                                                             std::span<const Value> values) {
  const std::string select =
      std::format("SELECT id, params = ?3 FROM {} WHERE scope = ?1 AND request_key = ?2", table);
  return step(db, select, values).transform([](const std::optional<Statement> &row) {
    return row ? std::optional{DuplicateKey{.existing = static_cast<std::uint64_t>(row->int64(0)),
                                            .same_params = row->int64(1) != 0}}
               : std::nullopt;
  });
}

// Looks the key up first (an INSERT ... ON CONFLICT DO NOTHING would still use up an id), then
// runs sql, which ends RETURNING id. values start with scope, request_key and params.
[[nodiscard]] Result<KeyedInsert>
insert_keyed(Db &db, std::string_view table, std::span<const Value> values, std::string_view sql) {
  auto existing = find_keyed(db, table, values.first(3));
  if (!existing) {
    return std::unexpected(existing.error());
  }
  if (*existing) {
    return **existing;
  }
  return step(db, sql, values).transform([](const std::optional<Statement> &row) {
    return KeyedInsert{static_cast<std::uint64_t>(row.value().int64(0))};
  });
}

// An order's params as insert_order_intent stores them (an omitted quantity is empty).
[[nodiscard]] std::string canonical(const domain::OrderParams &p) {
  const auto fields =
      row(name(p.instrument.value()), name(to_string(p.product)), name(to_string(p.side)),
          name(to_string(p.type)), name(to_string(p.purpose)), value(p.quantity), value(p.price),
          value(p.trigger));
  return canonical(std::span<const Value>{fields});
}

// The enum named text in names (the reverse of at), or nullopt.
template <typename Enum>
[[nodiscard]] std::optional<Enum> parse_name(const auto &names, std::string_view text) {
  const auto *const found = std::ranges::find(names, text);
  return found == names.end() ? std::nullopt
                              : std::optional{static_cast<Enum>(found - names.begin())};
}
// The bucket in columns first (account), first + 1 and first + 2, or nullopt when invalid.
[[nodiscard]] std::optional<domain::BucketKey> bucket_at(const Statement &r, int first) {
  auto instrument = domain::InstrumentId::parse(r.text(first + 1));
  const auto product = domain::parse_product(r.text(first + 2));
  if (!instrument || !product) {
    return std::nullopt;
  }
  return domain::BucketKey{.account = std::string{r.text(first)},
                           .instrument = std::move(*instrument),
                           .product = *product};
}

// A nullable column read with parse (outer nullopt: the text does not parse).
template <typename T>
[[nodiscard]] std::optional<std::optional<T>> nullable_at(const Statement &r, int c, auto parse) {
  if (r.is_null(c)) {
    return std::optional<T>{};
  }
  auto parsed = parse(r.text(c));
  if (!parsed) {
    return std::nullopt;
  }
  return std::optional<T>{std::move(*parsed)}; // NOLINT(bugprone-optional-value-conversion)
}
[[nodiscard]] std::optional<domain::Quantity> quantity_at(const Statement &r, int c) {
  return r.is_null(c) ? std::nullopt : std::optional{domain::Quantity(r.int64(c))};
}
// Integer columns the domain bounds: a nullable quantity NULL or > 0 (a NOT NULL one is compared
// directly), NOT NULL flags 0 or 1.
[[nodiscard]] bool positive(const Statement &r, int c) { return r.is_null(c) || r.int64(c) > 0; }
[[nodiscard]] bool flags(const Statement &r, auto... c) {
  return ((r.int64(c) == 0 || r.int64(c) == 1) && ...);
}
// Steps through every row of sql (see step; values bound to ?1, ...) with read, which returns false
// on a stored value that does not parse: then SQLITE_CORRUPT.
[[nodiscard]] Result<void> each_row(Db &db, std::string_view sql, auto read,
                                    std::span<const Value> values = {}) {
  auto found = step(db, sql, values);
  Statement *const r = found && *found ? &**found : nullptr;
  Result<bool> more = found.transform([&](const auto & /*row*/) { return r != nullptr; });
  for (; more && *more; more = r->step()) {
    if (!read(std::as_const(*r))) {
      return std::unexpected(error(SQLITE_CORRUPT, "invalid stored value: " + std::string{sql}));
    }
  }
  return more.transform([](bool /*end*/) {});
}

// The load_all readers, each into its part of out, by id.
[[nodiscard]] Result<void> read_orders(Db &db, JournalState &out) {
  return each_row(
      db, R"sql(SELECT account, instrument, product, id, scope, request_key, side,
      order_type, purpose, quantity, current_price, current_trigger, resolved_quantity, status,
      broker_order_id, cancel_pending, cancel_unconfirmed, modify_pending, revision, reject_reason
      FROM orders ORDER BY id)sql",
      [&](const Statement &r) {
        auto bucket = bucket_at(r, 0);
        auto key = domain::RequestKey::parse(r.text(5));
        const auto side = domain::parse_side(r.text(6));
        const auto type = domain::parse_order_type(r.text(7));
        const auto purpose = domain::parse_purpose(r.text(8));
        auto price = nullable_at<domain::Decimal>(r, 10, domain::Decimal::parse);
        auto trigger = nullable_at<domain::Decimal>(r, 11, domain::Decimal::parse);
        const auto status = domain::parse_order_status(r.text(13));
        if (!bucket || !key || !side || !type || !purpose || !price || !trigger || !status ||
            !positive(r, 9) || r.int64(12) <= 0 || !flags(r, 15, 16, 17) || r.int64(18) < 0) {
          return false;
        }
        out.orders.push_back(
            {.account = std::move(bucket->account),
             .order = {.engine_order_id = static_cast<std::uint64_t>(r.int64(3)),
                       .scope = std::string{r.text(4)},
                       .request_key = std::move(*key),
                       .params = {.instrument = std::move(bucket->instrument),
                                  .product = bucket->product,
                                  .side = *side,
                                  .type = *type,
                                  .purpose = *purpose,
                                  .quantity = quantity_at(r, 9),
                                  .price = *price,
                                  .trigger = *trigger},
                       .resolved = {.side = *side, .quantity = domain::Quantity(r.int64(12))},
                       .status = *status,
                       .broker_order_id =
                           r.is_null(14) ? std::nullopt : std::optional{std::string{r.text(14)}},
                       .cancel_pending = r.int64(15) != 0,
                       .cancel_unconfirmed = r.int64(16) != 0,
                       .modify_pending = r.int64(17) != 0,
                       .revision = static_cast<std::uint64_t>(r.int64(18)),
                       .reject_reason = r.text(19).empty()
                                            ? std::nullopt
                                            : std::optional{std::string{r.text(19)}}}});
        return true;
      });
}

[[nodiscard]] Result<void> read_actions(Db &db, JournalState &out) {
  return each_row(db, R"sql(SELECT id, engine_order_id, kind, scope, request_key, quantity, price,
      trigger_price, status, reject_reason FROM order_actions ORDER BY id)sql",
                  [&](const Statement &r) {
                    const auto kind = parse_name<ActionKind>(kinds, r.text(2));
                    auto key = nullable_at<domain::RequestKey>(r, 4, domain::RequestKey::parse);
                    auto price = nullable_at<domain::Decimal>(r, 6, domain::Decimal::parse);
                    auto trigger = nullable_at<domain::Decimal>(r, 7, domain::Decimal::parse);
                    const auto status = parse_name<ActionStatus>(statuses, r.text(8));
                    if (!kind || !key || !price || !trigger || !status || !positive(r, 5)) {
                      return false;
                    }
                    out.actions.push_back(
                        {.id = static_cast<std::uint64_t>(r.int64(0)),
                         .action = {.engine_order_id = static_cast<std::uint64_t>(r.int64(1)),
                                    .kind = *kind,
                                    .scope = std::string{r.text(3)},
                                    .request_key = std::move(*key),
                                    .quantity = quantity_at(r, 5),
                                    .price = *price,
                                    .trigger = *trigger,
                                    .status = *status},
                         .reject_reason = std::string{r.text(9)}});
                    return true;
                  });
}

[[nodiscard]] Result<void> read_fills(Db &db, JournalState &out) {
  return each_row(
      db, R"sql(SELECT broker, engine_order_id, broker_order_id, account, instrument,
      product, broker_fill_id, side, quantity, price, provider_ns, overfill
      FROM fills ORDER BY id)sql",
      [&](const Statement &r) {
        auto bucket = bucket_at(r, 3);
        const auto side = domain::parse_side(r.text(7));
        auto price = domain::Decimal::parse(r.text(9));
        if (!bucket || !side || !price || r.int64(8) <= 0 || !flags(r, 11)) {
          return false;
        }
        out.fills.push_back(
            {.broker = std::string{r.text(0)},
             .engine_order_id = r.is_null(1)
                                    ? std::nullopt
                                    : std::optional{static_cast<std::uint64_t>(r.int64(1))},
             .broker_order_id = r.is_null(2) ? std::nullopt : std::optional{std::string{r.text(2)}},
             .bucket = std::move(*bucket),
             .fill = {.broker_fill_id = std::string{r.text(6)},
                      .side = *side,
                      .quantity = domain::Quantity(r.int64(8)),
                      .price = *price,
                      .provider_ns = r.int64(10)},
             .overfill = r.int64(11) != 0});
        return true;
      });
}

[[nodiscard]] Result<void> read_buckets(Db &db, JournalState &out) {
  return each_row(db, R"sql(SELECT account, instrument, product, ambiguous, reason, since_ns
      FROM buckets WHERE ambiguous != 0 ORDER BY account, instrument, product)sql",
                  [&](const Statement &r) { // ambiguous = 0 is skipped: Phase 2 never clears it
                    auto bucket = bucket_at(r, 0);
                    if (!bucket || r.int64(3) != 1 || r.text(4).empty() || r.is_null(5)) {
                      return false;
                    }
                    out.ambiguous.push_back({.bucket = std::move(*bucket),
                                             .reason = std::string{r.text(4)},
                                             .since_ns = r.int64(5)});
                    return true;
                  });
}

[[nodiscard]] Result<void> read_deployments(Db &db, JournalState &out) {
  return each_row(db, "SELECT id, state, reason, updated_ns FROM deployments ORDER BY id",
                  [&](const Statement &r) {
                    const auto state = parse_name<DeploymentState>(deployment_states, r.text(1));
                    if (!state || r.text(0).empty() ||
                        (*state == DeploymentState::stopped && r.text(2).empty())) {
                      return false; // D6: a stop has its reason
                    }
                    out.deployments.push_back({.id = std::string{r.text(0)},
                                               .state = *state,
                                               .reason = std::string{r.text(2)},
                                               .updated_ns = r.int64(3)});
                    return true;
                  });
}

// Checks what find_running does not read: every operation's state and kind, every step's state.
[[nodiscard]] Result<void> check_operations(Db &db, JournalState & /*out*/) {
  return each_row(db, R"sql(SELECT state, kind FROM operations
      UNION ALL SELECT NULL, state FROM operation_steps)sql",
                  [](const Statement &r) {
                    return (r.is_null(0) ||
                            parse_name<OperationState>(operation_states, r.text(0))) &&
                           !r.text(1).empty();
                  });
}

// SQLITE_CONSTRAINT when the fill (values as insert_fill's) has an order (?3) of another bucket
// (?7-?9) or side (?4); an unknown order is left to the foreign key. orders.side is params.side,
// which load_all reads back as resolved.side too (one stored side).
[[nodiscard]] Result<void> check_fill_order(Db &db, std::span<const Value> values) {
  return step(db, R"sql(SELECT 1 FROM orders WHERE id = ?3 AND (account IS NOT ?7
      OR instrument IS NOT ?8 OR product IS NOT ?9 OR side IS NOT ?4))sql",
              values.first(9))
      .and_then([](const std::optional<Statement> &other) -> Result<void> {
        if (other) {
          return std::unexpected(error(SQLITE_CONSTRAINT, "fill of another bucket or side"));
        }
        return {};
      });
}

} // namespace

store::Result<Journal> Journal::open(store::Db &db) {
  auto stmt = db.migrate(migrations).and_then([&db] {
    return db.prepare("SELECT db_instance_id FROM meta");
  });
  auto row = stmt.and_then([](auto &meta) { return meta.step(); });
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  const std::string_view id = *row ? stmt->text(0) : "";
  if (id.size() != 6 || id.find_first_not_of(base36) != std::string_view::npos) {
    return std::unexpected(store::DbError{.kind = store::DbErrorKind::sqlite,
                                          .code = SQLITE_CORRUPT,
                                          .message = "meta has no valid db_instance_id"});
  }
  return Journal{db, std::string{id}};
}

std::string Journal::tag(std::uint64_t engine_order_id) const {
  std::array<char, 13> id{}; // UINT64_MAX has 13 base36 digits
  auto *const end = std::to_chars(id.data(), id.data() + id.size(), engine_order_id, 36).ptr;
  return "tp" + instance_id_ + std::string(id.data(), end);
}

std::optional<std::uint64_t> Journal::order_id(std::string_view tag) const {
  const std::string_view digits = tag.substr(std::min(tag.size(), 2 + instance_id_.size()));
  std::uint64_t id = 0;
  const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), id, 36);
  if (error != std::errc{} || end != digits.data() + digits.size() || this->tag(id) != tag) {
    return std::nullopt;
  }
  return id;
}

Result<KeyedInsert> Journal::insert_order_intent(std::string_view account,
                                                 const domain::Order &order) {
  const domain::OrderParams &p = order.params;
  auto values =
      row(name(order.scope), name(order.request_key.value()), nullptr, name(account),
          name(p.instrument.value()), name(to_string(p.product)), name(to_string(p.side)),
          name(to_string(p.type)), name(to_string(p.purpose)), value(p.quantity), value(p.price),
          value(p.trigger), order.resolved.quantity.units(), name(to_string(order.status)),
          flag(order.cancel_pending), flag(order.cancel_unconfirmed), flag(order.modify_pending),
          id_value(order.revision));
  values[2] = canonical(p);
  auto inserted =
      insert_keyed(*db_, "orders", values, R"sql(INSERT INTO orders (scope, request_key, params,
      account, instrument, product, side, order_type, purpose, quantity, price, trigger_price,
      resolved_quantity, status, cancel_pending, cancel_unconfirmed, modify_pending, revision,
      current_price, current_trigger) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12,
      ?13, ?14, ?15, ?16, ?17, ?18, ?11, ?12) RETURNING id)sql");
  if (const auto *id = inserted ? std::get_if<std::uint64_t>(&*inserted) : nullptr) {
    return update_one(*db_, "UPDATE orders SET tag = ?2 WHERE id = ?1 RETURNING id",
                      row(id_value(*id), name(tag(*id))))
        .transform([&] { return *inserted; });
  }
  return inserted;
}

Result<std::optional<DuplicateKey>> Journal::find_order_key(std::string_view scope,
                                                            const domain::RequestKey &key,
                                                            const domain::OrderParams &params) {
  return find_keyed(*db_, "orders", row(name(scope), name(key.value()), canonical(params)));
}

Result<void> Journal::update_order(const domain::Order &order) {
  const std::string reject_reason = order.reject_reason.value_or("");
  const auto values =
      row(id_value(order.engine_order_id), name(to_string(order.status)),
          order.broker_order_id ? name(*order.broker_order_id) : nullptr,
          order.resolved.quantity.units(), flag(order.cancel_pending),
          flag(order.cancel_unconfirmed), flag(order.modify_pending), id_value(order.revision),
          text_or_null(reject_reason), value(order.params.price), value(order.params.trigger));
  return update_one(*db_, R"sql(UPDATE orders SET status = ?2, broker_order_id = ?3,
      resolved_quantity = ?4, cancel_pending = ?5, cancel_unconfirmed = ?6, modify_pending = ?7,
      revision = ?8, reject_reason = coalesce(?9, reject_reason), current_price = ?10,
      current_trigger = ?11 WHERE id = ?1 RETURNING id)sql",
                    values);
}

namespace {
// An action's row as insert_order_action binds it; its params are the order and the new values.
[[nodiscard]] std::vector<Value> action_row(const OrderAction &action) {
  const auto key = action.request_key ? name(action.request_key->value()) : nullptr;
  auto values = row(name(action.scope), key, nullptr, id_value(action.engine_order_id),
                    value(action.quantity), value(action.price), value(action.trigger),
                    name(at(kinds, action.kind)), name(at(statuses, action.status)));
  values[2] = canonical(std::span{values}.subspan(3, 4));
  return values;
}
} // namespace

Result<std::optional<DuplicateKey>> Journal::find_action_key(const OrderAction &action) {
  const auto values = action_row(action);
  return find_keyed(*db_, "order_actions", std::span{values}.first(3));
}

Result<KeyedInsert> Journal::insert_order_action(const OrderAction &action) {
  const auto values = action_row(action);
  return insert_keyed(*db_, "order_actions", values,
                      R"sql(INSERT INTO order_actions (scope, request_key, params,
      engine_order_id, quantity, price, trigger_price, kind, status)
      VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) RETURNING id)sql");
}

Result<void> Journal::update_order_action(std::uint64_t id, ActionStatus status,
                                          std::string_view reject_reason) {
  const auto values = row(id_value(id), name(at(statuses, status)), text_or_null(reject_reason));
  return update_one(*db_, R"sql(UPDATE order_actions SET status = ?2,
      reject_reason = coalesce(?3, reject_reason) WHERE id = ?1 RETURNING id)sql",
                    values);
}

Result<FillInsert> Journal::insert_fill(const FillRecord &record) {
  const domain::Fill &f = record.fill;
  if (f.broker_fill_id.empty()) {
    return std::unexpected(error(SQLITE_CONSTRAINT, "empty broker_fill_id"));
  }
  const auto values = row(
      name(record.broker), name(f.broker_fill_id),
      record.engine_order_id ? id_value(*record.engine_order_id) : nullptr, name(to_string(f.side)),
      value(f.quantity), record.broker_order_id ? name(*record.broker_order_id) : nullptr,
      name(record.bucket.account), name(record.bucket.instrument.value()),
      name(to_string(record.bucket.product)), value(f.price), f.provider_ns, flag(record.overfill));
  // Looked up first, as in insert_keyed (the UNIQUE is a backstop), by broker and fill id; compares
  // side, quantity, bucket (?7-?9) and the order (?3); ?6, the broker order id, is not compared.
  // The CASE yields the index into outcomes.
  constexpr std::array outcomes{FillInsert::conflict, FillInsert::duplicate, FillInsert::attached};
  auto known = step(*db_, R"sql(SELECT id, CASE WHEN side IS NOT ?4 OR quantity IS NOT ?5
      OR account IS NOT ?7 OR instrument IS NOT ?8 OR product IS NOT ?9 THEN 0
      WHEN engine_order_id IS ?3 THEN 1 WHEN engine_order_id IS NULL THEN 2 ELSE 0 END
      FROM fills WHERE broker = ?1 AND broker_fill_id = ?2)sql",
                    std::span{values}.first(9))
                   .transform([&](const std::optional<Statement> &found) {
                     using Known = std::optional<std::pair<std::int64_t, FillInsert>>;
                     return found ? Known{{found->int64(0),
                                           outcomes.at(static_cast<std::size_t>(found->int64(1)))}}
                                  : Known{};
                   });
  if (!known) {
    return std::unexpected(std::move(known.error()));
  }
  if (!*known) {
    return check_fill_order(*db_, values)
        .and_then([&] {
          return step(*db_, R"sql(INSERT INTO fills (broker, broker_fill_id, engine_order_id, side,
      quantity, broker_order_id, account, instrument, product, price, provider_ns, overfill)
      VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12))sql",
                      values);
        })
        .transform([](const auto & /*done*/) { return FillInsert::inserted; });
  }
  const auto [id, outcome] = **known;
  if (outcome != FillInsert::attached) {
    return outcome;
  }
  return check_fill_order(*db_, values)
      .and_then([&] {
        return update_one(*db_, R"sql(UPDATE fills SET engine_order_id = ?2,
      broker_order_id = coalesce(broker_order_id, ?3), overfill = ?4 WHERE id = ?1 RETURNING id)sql",
                          row(id, values[2], values[5], values[11]));
      })
      .transform([] { return FillInsert::attached; });
}

Result<bool> Journal::set_bucket_ambiguous(const domain::BucketKey &bucket, std::string_view reason,
                                           std::int64_t since_ns) {
  if (reason.empty()) {
    return std::unexpected(error(SQLITE_CONSTRAINT, "empty ambiguity reason"));
  }
  const auto values = row(name(bucket.account), name(bucket.instrument.value()),
                          name(to_string(bucket.product)), name(reason), since_ns);
  // A row comes back only when inserted or updated: never over an ambiguous bucket.
  return step(*db_, R"sql(INSERT INTO buckets (account, instrument, product, ambiguous, reason,
      since_ns) VALUES (?1, ?2, ?3, 1, ?4, ?5) ON CONFLICT (account, instrument, product)
      DO UPDATE SET ambiguous = 1, reason = ?4, since_ns = ?5 WHERE ambiguous = 0 RETURNING 1)sql",
              values)
      .transform([](const std::optional<Statement> &row) { return row.has_value(); });
}

Result<void> Journal::set_deployment_state(std::string_view id, DeploymentState state,
                                           std::string_view reason, std::int64_t updated_ns) {
  if (id.empty() || (state == DeploymentState::stopped && reason.empty())) {
    return std::unexpected(
        error(SQLITE_CONSTRAINT, id.empty() ? "empty deployment id" : "empty stop reason"));
  }
  const auto values =
      row(name(id), name(at(deployment_states, state)), text_or_null(reason), updated_ns);
  // The upsert names its target: without one, a clash on one_active_deployment would update the
  // active row instead of failing.
  return step(*db_, R"sql(INSERT INTO deployments (id, state, reason, updated_ns)
      VALUES (?1, ?2, ?3, ?4) ON CONFLICT (id) DO UPDATE SET state = ?2, reason = ?3,
      updated_ns = ?4)sql",
              values)
      .transform([](const auto & /*done*/) {});
}

Result<std::uint64_t> Journal::append_event(std::int64_t at_ns, std::string_view kind,
                                            std::string_view detail) {
  if (kind.empty()) {
    return std::unexpected(error(SQLITE_CONSTRAINT, "empty event kind"));
  }
  return step(*db_, "INSERT INTO events (at_ns, kind, detail) VALUES (?1, ?2, ?3) RETURNING id",
              row(at_ns, name(kind), name(detail)))
      .transform([](const std::optional<Statement> &row) {
        return static_cast<std::uint64_t>(row.value().int64(0));
      });
}

Result<std::vector<std::pair<std::string, std::string>>>
Journal::events_of(std::span<const std::string_view> wanted) {
  std::string sql = "SELECT kind, detail FROM events WHERE kind IN (";
  std::vector<Value> values;
  for (const std::string_view kind : wanted) {
    sql += std::format("{}?{}", values.empty() ? "" : ", ", values.size() + 1);
    values.push_back(name(kind));
  }
  std::vector<std::pair<std::string, std::string>> events;
  return each_row(
             *db_, sql + ") ORDER BY id",
             [&](const Statement &r) {
               events.emplace_back(r.text(0), r.text(1));
               return true;
             },
             values)
      .transform([&] { return std::move(events); });
}

Result<std::uint64_t> Journal::create_operation(std::string_view kind,
                                                std::string_view deployment_id,
                                                std::int64_t created_ns) {
  if (kind.empty()) {
    return std::unexpected(error(SQLITE_CONSTRAINT, "empty operation kind"));
  }
  return step(*db_, R"sql(INSERT INTO operations (kind, state, deployment_id, created_ns)
      VALUES (?1, ?2, ?3, ?4) RETURNING id)sql",
              row(name(kind), name(at(operation_states, OperationState::running)),
                  text_or_null(deployment_id), created_ns))
      .transform([](const std::optional<Statement> &row) {
        return static_cast<std::uint64_t>(row.value().int64(0));
      });
}

Result<void> Journal::update_operation(std::uint64_t id, OperationState state,
                                       std::string_view detail) {
  return update_one(*db_, R"sql(UPDATE operations SET state = ?2, detail = ?3
      WHERE id = ?1 AND state = ?4 RETURNING id)sql",
                    row(id_value(id), name(at(operation_states, state)), text_or_null(detail),
                        name(at(operation_states, OperationState::running))));
}

Result<void> Journal::set_operation_step(std::uint64_t operation_id, const OperationStep &step) {
  if (step.state.empty()) {
    return std::unexpected(error(SQLITE_CONSTRAINT, "empty step state"));
  }
  const auto values =
      row(id_value(operation_id), name(step.bucket.account), name(step.bucket.instrument.value()),
          name(to_string(step.bucket.product)), name(step.state),
          step.deadline_ns ? Value{*step.deadline_ns} : Value{}, text_or_null(step.detail));
  return engine::step(*db_, R"sql(INSERT INTO operation_steps (operation_id, account, instrument,
      product, state, deadline_ns, detail) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
      ON CONFLICT (operation_id, account, instrument, product)
      DO UPDATE SET state = ?5, deadline_ns = ?6, detail = ?7)sql",
                      values)
      .transform([](const auto & /*done*/) {});
}

Result<std::optional<Operation>> Journal::find_running() {
  // One row per step in the order first set (the LEFT JOIN gives one with NULL steps when none).
  auto found = step(*db_, R"sql(SELECT o.id, o.kind, o.deployment_id, o.created_ns, o.detail,
      s.account, s.instrument, s.product, s.state, s.deadline_ns, s.detail,
      (SELECT count(*) FROM operations WHERE state = ?1) FROM operations o LEFT JOIN operation_steps s ON s.operation_id = o.id
      WHERE o.id = (SELECT min(id) FROM operations WHERE state = ?1) ORDER BY s.id)sql",
                    row(name(at(operation_states, OperationState::running))));
  if (!found || !*found) {
    return found.transform([](const auto & /*none*/) { return std::optional<Operation>{}; });
  }
  Statement &r = **found;
  if (r.int64(11) > 1) {
    return std::unexpected(error(SQLITE_CORRUPT, "more than one running operation"));
  }
  Operation op{.id = static_cast<std::uint64_t>(r.int64(0)),
               .kind = std::string{r.text(1)},
               .deployment_id = std::string{r.text(2)},
               .created_ns = r.int64(3),
               .detail = std::string{r.text(4)}};
  Result<bool> more = !r.is_null(5);
  for (; more && *more; more = r.step()) {
    auto bucket = bucket_at(r, 5);
    if (!bucket) {
      return std::unexpected(error(SQLITE_CORRUPT, "operation step with an invalid bucket"));
    }
    op.steps.push_back({.bucket = std::move(*bucket),
                        .state = std::string{r.text(8)},
                        .deadline_ns = r.is_null(9) ? std::nullopt : std::optional{r.int64(9)},
                        .detail = std::string{r.text(10)}});
  }
  return more.transform([&](bool /*end*/) { return std::optional{std::move(op)}; });
}

Result<JournalState> Journal::load_all() {
  JournalState out;
  for (auto *const read :
       {read_orders, read_actions, read_fills, read_buckets, read_deployments, check_operations}) {
    if (auto done = read(*db_, out); !done) {
      return std::unexpected(std::move(done.error()));
    }
  }
  for (const FillRecord &f : out.fills) { // Order::fills and filled are not stored (IMPL-231)
    if (!f.engine_order_id) {
      continue;
    }
    const auto found =
        std::ranges::lower_bound(out.orders, *f.engine_order_id, {},
                                 [](const OrderRecord &o) { return o.order.engine_order_id; });
    const bool known =
        found != out.orders.end() && found->order.engine_order_id == *f.engine_order_id;
    auto filled = known ? found->order.filled.add(f.fill.quantity)
                        : std::unexpected(domain::QuantityError::overflow);
    if (!filled || f.fill.side != found->order.resolved.side ||
        f.bucket.account != found->account ||
        f.bucket.instrument != found->order.params.instrument ||
        f.bucket.product != found->order.params.product ||
        !found->order.fills.try_emplace(f.fill.broker_fill_id, f.fill.quantity, f.fill.side)
             .second) {
      return std::unexpected(error(SQLITE_CORRUPT, "fill " + f.fill.broker_fill_id + " of order " +
                                                       std::to_string(*f.engine_order_id)));
    }
    found->order.filled = *filled;
    domain::Quantity &net = out.platform_nets[f.bucket];
    const auto moved = domain::add_fill(net, f.fill.side, f.fill.quantity);
    if (!moved) {
      return std::unexpected(error(SQLITE_CORRUPT, "platform net overflow"));
    }
    net = *moved;
  }
  return find_running().transform([&](std::optional<Operation> &&running) {
    out.running = std::move(running);
    return std::move(out);
  });
}

} // namespace tp::engine
