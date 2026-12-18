#include "order_fixture.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"
#include "tp/testing/temp_dir.hpp"

#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::store::Db;

// NOLINTBEGIN(bugprone-unchecked-optional-access): fixture values are set in SetUp
class JournalTest : public tp::test::TempDirTest {
protected:
  void SetUp() override {
    TempDirTest::SetUp();
    if (!HasFatalFailure()) {
      reopen();
    }
  }
  void reopen() {
    tx_.reset();
    journal_.reset(); // first: the journal must not outlive its Db
    db_.reset();
    auto db = Db::open(dir() + "/engine.db");
    ASSERT_TRUE(db) << db.error().message;
    db_.emplace(std::move(*db));
    auto journal = Journal::open(*db_);
    ASSERT_TRUE(journal) << journal.error().message;
    journal_.emplace(std::move(*journal));
    tx_.emplace(db_->begin().value());
  }
  void end_transaction() { ASSERT_TRUE(std::move(*tx_).commit()); }
  // The first column of sql's first row as text, "" when there is none.
  std::string query(const std::string &sql) {
    auto stmt = db_->prepare(sql);
    return stmt && stmt->step().value_or(false) ? std::string{stmt->text(0)} : "";
  }
  Db &db() { return *db_; }
  Journal &journal() { return *journal_; }
  KeyedInsert order(std::string_view key, Decimal price, std::string_view scope = "s1") {
    Order o = test::order_in(OrderStatus::pending_submit);
    o.scope = scope;
    o.request_key = RequestKey::parse(key).value();
    o.params.price = price;
    return journal_->insert_order_intent("ACC", o).value();
  }
  KeyedInsert modify(std::uint64_t order, std::string_view key, std::int64_t quantity) {
    const OrderAction modify{.engine_order_id = order,
                             .scope = "s1",
                             .request_key = RequestKey::parse(key),
                             .quantity = Quantity(quantity)};
    return journal_->insert_order_action(modify).value();
  }
  // Fill F1 at 1500.05 in ACC NSE:INFY intraday; an order's fill carries broker order id B1.
  static FillRecord record(std::optional<std::uint64_t> engine_order_id, std::int64_t quantity = 40,
                           Side side = Side::buy) {
    return {.broker = "fake",
            .engine_order_id = engine_order_id,
            .broker_order_id = engine_order_id ? std::optional<std::string>{"B1"} : std::nullopt,
            .bucket = {.account = "ACC",
                       .instrument = instrument("NSE:INFY"),
                       .product = Product::intraday},
            .fill = {.broker_fill_id = "F1",
                     .side = side,
                     .quantity = Quantity(quantity),
                     .price = price("1500.05"),
                     .provider_ns = 1}};
  }
  tp::store::Result<FillInsert> fill(std::optional<std::uint64_t> engine_order_id,
                                     std::int64_t quantity = 40, Side side = Side::buy) {
    return journal_->insert_fill(record(engine_order_id, quantity, side));
  }
  tp::store::Result<FillInsert> fill_with(std::optional<std::uint64_t> engine_order_id, auto edit) {
    FillRecord r = record(engine_order_id);
    edit(r);
    return journal_->insert_fill(r);
  }
  static OrderAction cancel(std::uint64_t engine_order_id) {
    return {.engine_order_id = engine_order_id, .kind = ActionKind::cancel, .scope = "s1"};
  }
  static Decimal price(const char *text) { return Decimal::parse(text).value(); }
  static InstrumentId instrument(const char *text) { return InstrumentId::parse(text).value(); }
  static BucketKey bucket(const char *text) {
    return {.account = "ACC", .instrument = instrument(text), .product = Product::intraday};
  }

private:
  std::optional<Db> db_; // declared first: destroyed after the journal and the transaction
  std::optional<Journal> journal_;
  std::optional<tp::store::Transaction> tx_;
};
// NOLINTEND(bugprone-unchecked-optional-access)

int code(const auto &result) { return result ? 0 : result.error().code; }

// other (with an order) is refused, both to insert and to attach once recorded without it.
void expect_refused(Journal &journal, FillRecord other) {
  SCOPED_TRACE(other.fill.broker_fill_id);
  EXPECT_EQ(code(journal.insert_fill(other)), SQLITE_CONSTRAINT);
  const auto order = std::exchange(other.engine_order_id, std::nullopt);
  EXPECT_EQ(journal.insert_fill(other), FillInsert::inserted);
  other.engine_order_id = order;
  EXPECT_EQ(code(journal.insert_fill(other)), SQLITE_CONSTRAINT);
}

bool duplicate(const KeyedInsert &got, std::uint64_t existing, bool same_params) {
  const auto *dup = std::get_if<DuplicateKey>(&got);
  return dup != nullptr && dup->existing == existing && dup->same_params == same_params;
}

// A raw orders row with request key `key`.
std::string insert_order(const std::string &key) {
  return "INSERT INTO orders (scope, request_key, params, account, instrument, product, side, "
         "order_type, purpose, resolved_quantity, status, cancel_pending, cancel_unconfirmed, "
         "modify_pending, revision) VALUES ('s1', '" +
         key +
         "', '', 'ACC', 'NSE:INFY', 'intraday', 'buy', 'market', 'order', 1, "
         "'pending_submit', 0, 0, 0, 0)";
}

TEST_F(JournalTest, MigrationCreatesAllTables) {
  EXPECT_EQ(query("SELECT group_concat(name, ' ') FROM (SELECT name FROM pragma_table_list "
                  "WHERE schema = 'main' AND strict ORDER BY name)"),
            "buckets deployments events fills meta operation_steps operations order_actions "
            "orders");
  EXPECT_EQ(db().user_version().value_or(0), 1);
  const std::string instance{journal().instance_id()};
  EXPECT_EQ(instance.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz"), std::string::npos);
  EXPECT_EQ(instance.size(), 6U);
  EXPECT_EQ(journal().tag(0), "tp" + instance + "0");
  EXPECT_EQ(journal().tag(71), "tp" + instance + "1z");
  reopen(); // migrated once; the instance id is kept
  EXPECT_EQ(journal().instance_id(), instance);
}

// Journal::order_id is the inverse of Journal::tag and accepts nothing else.
TEST_F(JournalTest, OrderIdDecodesTag) {
  const std::string instance{journal().instance_id()};
  for (const std::uint64_t id : {std::uint64_t{0}, std::uint64_t{71}, std::uint64_t{1} << 63U}) {
    EXPECT_EQ(journal().order_id(journal().tag(id)), id); // the inverse of tag
  }
  for (const std::string &other : {"tp" + instance + "1Z", "tp" + instance + "01z",
                                   "TP" + instance + "1z", "tp" + instance, std::string{}}) {
    EXPECT_EQ(journal().order_id(other), std::nullopt) << other;
  }
}

TEST_F(JournalTest, AutoincrementIdsNeverReused) {
  EXPECT_EQ(query("SELECT group_concat(name, ' ') FROM (SELECT name FROM sqlite_schema "
                  "WHERE sql LIKE '%id INTEGER PRIMARY KEY AUTOINCREMENT%' ORDER BY name)"),
            "events fills operation_steps operations order_actions orders");
  ASSERT_TRUE(db().exec(insert_order("k1")) && db().exec(insert_order("k2")));
  ASSERT_TRUE(db().exec("DELETE FROM orders WHERE id = 2"));
  ASSERT_TRUE(db().exec(insert_order("k3")));
  EXPECT_EQ(query("SELECT group_concat(id) FROM orders"), "1,3");
}

TEST_F(JournalTest, ForeignKeysEnforced) {
  EXPECT_EQ(code(db().exec("INSERT INTO fills (broker, broker_fill_id, engine_order_id, side, "
                           "quantity, account, instrument, product, price, provider_ns, overfill) "
                           "VALUES ('fake', 'F1', 99, 'buy', 1, 'ACC', 'NSE:INFY', 'intraday', "
                           "'1', 1, 0)")),
            SQLITE_CONSTRAINT_FOREIGNKEY);
  EXPECT_EQ(code(db().exec("INSERT INTO order_actions (scope, params, engine_order_id, kind, "
                           "status) VALUES ('s1', '', 99, 'cancel', 'pending')")),
            SQLITE_CONSTRAINT_FOREIGNKEY);
  EXPECT_EQ(code(db().exec("INSERT INTO operation_steps (operation_id, account, instrument, "
                           "product, state) VALUES (99, 'ACC', 'NSE:INFY', 'intraday', 'x')")),
            SQLITE_CONSTRAINT_FOREIGNKEY);
}

TEST_F(JournalTest, ConstraintsEnforced) {
  const auto fill = [](const std::string &id) {
    return "INSERT INTO fills (broker, broker_fill_id, side, quantity, account, instrument, "
           "product, price, provider_ns, overfill) VALUES ('fake', '" +
           id + "', 'buy', 1, 'ACC', 'NSE:INFY', 'intraday', '1', 1, 0)";
  };
  const auto action = [](const std::string &key, const std::string &kind) {
    return "INSERT INTO order_actions (scope, request_key, params, engine_order_id, kind, status) "
           "VALUES ('s1', " +
           key + ", '', 1, '" + kind + "', 'pending')";
  };
  constexpr int unique = SQLITE_CONSTRAINT_UNIQUE;
  constexpr int check = SQLITE_CONSTRAINT_CHECK;
  const std::vector<std::pair<std::string, int>> cases{
      {insert_order("k1"), 0},
      {insert_order("k2"), 0},
      {insert_order("k1"), unique},
      {"UPDATE orders SET tag = 't' WHERE id = 1", 0},
      {"UPDATE orders SET tag = 't' WHERE id = 2", unique},
      {action("'k1'", "modify"), 0}, // order and action keys are separate namespaces
      {action("'k1'", "modify"), unique},
      {action("NULL", "modify"), check},
      {action("'k3'", "cancel"), check},
      {action("NULL", "other"), check},
      {fill("F1"), 0}, // engine_order_id NULL
      {fill("F1"), unique},
      {"INSERT INTO deployments VALUES ('d1', 'active', NULL, 1), ('d2', 'stopped', NULL, 1)", 0},
      {"UPDATE deployments SET state = 'active' WHERE id = 'd2'", unique},
      {"INSERT INTO meta VALUES (2, 'abcdef')", check},
      {"INSERT INTO operations (kind, state, deployment_id, created_ns) VALUES ('k', 's', 'd9', 1)",
       SQLITE_CONSTRAINT_FOREIGNKEY},
      {"UPDATE orders SET cancel_unconfirmed = 2", check},
      {"UPDATE orders SET resolved_quantity = 0", check},
      {"UPDATE orders SET revision = -1", check},
      {"UPDATE fills SET quantity = 0", check},
      {"UPDATE fills SET product = 'cnc'", check},
      {"UPDATE fills SET overfill = 2", check},
      {"UPDATE fills SET side = 'short'", check},
      {"UPDATE orders SET side = 'short'", check},
      {"UPDATE orders SET quantity = 0", check},
      {"UPDATE orders SET cancel_pending = 2", check},
      {"UPDATE orders SET modify_pending = 2", check},
      {"UPDATE order_actions SET quantity = 0", check},
  };
  for (const auto &[sql, expected] : cases) {
    EXPECT_EQ(code(db().exec(sql)), expected) << sql;
  }
  end_transaction(); // Journal::open migrates in its own transaction
  ASSERT_TRUE(db().exec("UPDATE meta SET db_instance_id = 'ABCDEF'"));
  EXPECT_EQ(code(Journal::open(db())), SQLITE_CORRUPT);
  ASSERT_TRUE(db().exec("UPDATE meta SET db_instance_id = 'abcdefg'"));
  EXPECT_EQ(code(Journal::open(db())), SQLITE_CORRUPT);
}

TEST_F(JournalTest, SameKeyDifferentParamsDetected) {
  EXPECT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  EXPECT_EQ(query("SELECT tag FROM orders WHERE id = 1"), journal().tag(1));
  EXPECT_TRUE(duplicate(order("k1", price("1500.0000")), 1, true)); // canonical decimals
  EXPECT_TRUE(duplicate(order("k1", price("1500.05")), 1, false));
  EXPECT_EQ(std::get<std::uint64_t>(order("k1", price("1500"), "s2")), 2U); // scoped keys
  Order o = test::order_in(OrderStatus::pending_submit);
  ASSERT_EQ(std::get<std::uint64_t>(journal().insert_order_intent("ACC", o).value()), 3U);
  o.params.quantity = std::nullopt; // the same key for a full-position exit: another request
  EXPECT_TRUE(duplicate(journal().insert_order_intent("ACC", o).value(), 3, false));
  EXPECT_EQ(query("SELECT params || current_price || ifnull(current_trigger, '-') FROM orders"),
            "NSE:INFY;intraday;buy;limit;order;100;1500;1500-");
}

TEST_F(JournalTest, ModifyKeyNamespaceSeparateFromOrderKeys) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  EXPECT_EQ(std::get<std::uint64_t>(modify(1, "k1", 200)), 1U); // the order's key is free here
  EXPECT_TRUE(duplicate(modify(1, "k1", 200), 1, true));
  EXPECT_TRUE(duplicate(modify(1, "k1", 300), 1, false));
  EXPECT_EQ(std::get<std::uint64_t>(modify(1, "k2", 300)), 2U);
  EXPECT_EQ(std::get<std::uint64_t>(order("k2", price("1500"))), 2U); // and the reverse
  EXPECT_TRUE(duplicate(modify(2, "k1", 200), 1, false)); // the same change of another order
}

// The schema's CHECK lists accept every domain name (to_string), so they cannot drift silently.
// Cancels are unkeyed: each one is a new action.
TEST_F(JournalTest, ChecksAcceptEveryDomainName) {
  Order o = test::order_in(OrderStatus::pending_submit);
  OrderAction action = cancel(1);
  // The % cycles below cover every enumerator: each length is its enum's last value (+1 from 0).
  static_assert(std::to_underlying(Product::normal) == 3 && std::to_underlying(Side::sell) == 2 &&
                std::to_underlying(OrderType::sl_m) == 4 &&
                std::to_underlying(Purpose::target) == 4 &&
                std::to_underlying(OrderStatus::unknown) == 8 &&
                std::to_underlying(ActionStatus::unknown) == 3);
  for (std::uint64_t i = 1; i <= 8; ++i) {
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): a valid key
    o.request_key = RequestKey::parse("k" + std::to_string(i)).value();
    o.params.product = static_cast<Product>(1 + (i % 3));
    o.params.side = static_cast<Side>(1 + (i % 2));
    o.params.type = static_cast<OrderType>(1 + (i % 4));
    o.params.purpose = static_cast<Purpose>(1 + (i % 4));
    o.status = static_cast<OrderStatus>(i);
    EXPECT_EQ(std::get<std::uint64_t>(journal().insert_order_intent("ACC", o).value()), i);
    action.status = static_cast<ActionStatus>(i % 4);
    EXPECT_EQ(std::get<std::uint64_t>(journal().insert_order_action(action).value()), i);
    FillRecord r = record(i, 40, o.params.side);
    r.fill.broker_fill_id = "F" + std::to_string(i);
    r.fill.provider_ns = static_cast<std::int64_t>(100 + i);
    r.bucket.product = o.params.product;
    r.overfill = i % 2 != 0;
    EXPECT_EQ(journal().insert_fill(r), FillInsert::inserted);
  }
  EXPECT_EQ(query("SELECT concat_ws('|', broker, broker_fill_id, engine_order_id, broker_order_id, "
                  "side, quantity, account, instrument, product, price, provider_ns, overfill) "
                  "FROM fills WHERE id = 3"),
            "fake|F3|3|B1|sell|40|ACC|NSE:INFY|intraday|1500.05|103|1");
}

TEST_F(JournalTest, UpdatesNeedTheRowAndATransaction) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  ASSERT_EQ(std::get<std::uint64_t>(modify(1, "m1", 200)), 1U);
  Order o = test::order_in(OrderStatus::rejected);
  o.engine_order_id = 1;
  o.revision = 3;
  o.params.price = price("1510.50");
  o.params.trigger = price("1500.10");
  o.reject_reason = "no margin";
  EXPECT_TRUE(journal().update_order(o));
  o.reject_reason = std::nullopt;
  EXPECT_TRUE(journal().update_order(o)); // keeps the reason
  EXPECT_TRUE(journal().update_order_action(1, ActionStatus::confirmed));
  EXPECT_EQ(query("SELECT status || broker_order_id || revision || reject_reason || current_price "
                  "|| current_trigger FROM orders"),
            "rejectedB13no margin1510.51500.1");
  EXPECT_EQ(query("SELECT status FROM order_actions"), "confirmed");
  EXPECT_EQ(code(journal().update_order_action(9, ActionStatus::rejected)), SQLITE_NOTFOUND);
  o.engine_order_id = 9;
  EXPECT_EQ(code(journal().update_order(o)), SQLITE_NOTFOUND);
  end_transaction();
  EXPECT_EQ(code(journal().update_order(o)), SQLITE_MISUSE);
  EXPECT_EQ(code(journal().insert_order_action(cancel(1))), SQLITE_MISUSE);
  reopen(); // the commit is durable
  EXPECT_EQ(query("SELECT count(*) || status || revision FROM orders"), "1rejected3");
}

TEST_F(JournalTest, DuplicateFillNotInserted) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  EXPECT_EQ(fill(1, 40), FillInsert::inserted);
  EXPECT_EQ(fill(1, 40), FillInsert::duplicate);
  ASSERT_TRUE(db().exec("UPDATE fills SET price = '1', provider_ns = 2"));
  EXPECT_EQ(fill(1, 40), FillInsert::duplicate); // the stored price and time are kept
  EXPECT_EQ(query("SELECT group_concat(quantity || side || broker_order_id || engine_order_id) "
                  "FROM fills"),
            "40buyB11");
  ASSERT_TRUE(db().exec("DELETE FROM fills"));
  EXPECT_EQ(fill(std::nullopt, 40), FillInsert::inserted); // external
  EXPECT_EQ(fill(std::nullopt, 40), FillInsert::duplicate);
  EXPECT_EQ(query("SELECT id || price || ifnull(engine_order_id, '-') || "
                  "ifnull(broker_order_id, '-') FROM fills"),
            "21500.05--"); // the duplicates used up no id
  end_transaction();
  EXPECT_EQ(code(fill(1, 40)), SQLITE_MISUSE);
}

TEST_F(JournalTest, FillConflictNotInserted) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  ASSERT_EQ(std::get<std::uint64_t>(order("k2", price("1500"))), 2U);
  ASSERT_EQ(fill(1, 40), FillInsert::inserted);
  EXPECT_EQ(fill(1, 41), FillInsert::conflict);
  EXPECT_EQ(fill(1, 40, Side::sell), FillInsert::conflict);
  EXPECT_EQ(fill(2, 40), FillInsert::conflict); // another order: apply_fill cannot see it
  EXPECT_EQ(fill(std::nullopt, 40), FillInsert::conflict); // known as a platform fill
  EXPECT_EQ(fill_with(1, [](FillRecord &r) { r.bucket.instrument = instrument("NSE:TCS"); }),
            FillInsert::conflict); // another bucket
  EXPECT_EQ(fill_with(1, [](FillRecord &r) { r.bucket.product = Product::normal; }),
            FillInsert::conflict);
  EXPECT_EQ(code(fill_with(1, [](FillRecord &r) { r.fill.broker_fill_id.clear(); })),
            SQLITE_CONSTRAINT);
  EXPECT_EQ(query("SELECT count(*) || quantity || side || engine_order_id || instrument || product "
                  "FROM fills"),
            "140buy1NSE:INFYintraday");
}

TEST_F(JournalTest, FillOfAnotherBucketOrSideThanItsOrderRefused) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U); // ACC NSE:INFY intraday buy
  std::vector<FillRecord> others(4, record(1));
  others[0].bucket.account = "ACC2";
  others[1].bucket.instrument = instrument("NSE:TCS");
  others[2].bucket.product = Product::normal;
  others[3].fill.side = Side::sell;
  for (std::size_t i = 0; i < others.size(); ++i) {
    others[i].fill.broker_fill_id = "F" + std::to_string(i + 2);
    expect_refused(journal(), others[i]);
  }
  ASSERT_EQ(fill(std::nullopt), FillInsert::inserted);
  EXPECT_EQ(fill(1), FillInsert::attached); // the order's bucket and side
  EXPECT_EQ(query("SELECT group_concat(x, ' ') FROM (SELECT broker_fill_id || "
                  "ifnull(engine_order_id, '-') AS x FROM fills ORDER BY id)"),
            "F2- F3- F4- F5- F11");
}

TEST_F(JournalTest, UnmatchedFillAttachedOnce) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  ASSERT_EQ(std::get<std::uint64_t>(order("k2", price("1500"))), 2U);
  ASSERT_EQ(fill_with(std::nullopt, [](FillRecord &r) { r.broker_order_id = "B9"; }),
            FillInsert::inserted);
  EXPECT_EQ(fill(1, 41), FillInsert::conflict);
  EXPECT_EQ(fill(1, 40, Side::sell), FillInsert::conflict);
  EXPECT_EQ(fill_with(1, [](FillRecord &r) { r.bucket.account = "ACC2"; }), FillInsert::conflict);
  EXPECT_EQ(query("SELECT ifnull(engine_order_id, '-') || broker_order_id || overfill FROM fills"),
            "-B90");
  EXPECT_EQ(fill_with(1, [](FillRecord &r) { r.overfill = true; }), FillInsert::attached);
  EXPECT_EQ(fill(1, 40), FillInsert::duplicate);
  EXPECT_EQ(fill(2, 40), FillInsert::conflict); // attached once
  EXPECT_EQ(query("SELECT count(*) || id || engine_order_id || broker_order_id || overfill "
                  "FROM fills"),
            "111B91"); // the stored broker order id is kept
}

TEST_F(JournalTest, AmbiguityKeepsFirstReason) {
  EXPECT_EQ(journal().set_bucket_ambiguous(bucket("NSE:INFY"), "EXTERNAL_FILL", 10), true);
  EXPECT_EQ(journal().set_bucket_ambiguous(bucket("NSE:INFY"), "OVERFILL", 20), false);
  EXPECT_EQ(journal().set_bucket_ambiguous(bucket("NSE:TCS"), "OVERFILL", 30), true);
  EXPECT_EQ(code(journal().set_bucket_ambiguous(bucket("NSE:SBIN"), "", 40)), SQLITE_CONSTRAINT);
  end_transaction(); // commits after the RETURNING statements and the failed write
  reopen();
  EXPECT_EQ(query("SELECT group_concat(x, ' ') FROM (SELECT instrument || ',' || ambiguous || ',' "
                  "|| reason || ',' || since_ns AS x FROM buckets ORDER BY instrument)"),
            "NSE:INFY,1,EXTERNAL_FILL,10 NSE:TCS,1,OVERFILL,30");
}

TEST_F(JournalTest, SecondActiveDeploymentRejectedByIndex) {
  EXPECT_TRUE(journal().set_deployment_state("d1", DeploymentState::active, "", 1));
  EXPECT_TRUE(journal().set_deployment_state("d1", DeploymentState::active, "", 2)); // same one
  EXPECT_EQ(code(journal().set_deployment_state("d2", DeploymentState::active, "", 3)),
            SQLITE_CONSTRAINT_UNIQUE);
  EXPECT_TRUE(journal().set_deployment_state("d2", DeploymentState::stopped, "OPERATOR_STOP", 4));
  EXPECT_EQ(code(journal().set_deployment_state("d2", DeploymentState::active, "", 5)),
            SQLITE_CONSTRAINT_UNIQUE);
  const auto *const states = "SELECT group_concat(x, ' ') FROM (SELECT id || ',' || state || ',' "
                             "|| coalesce(reason, '-') || ',' || updated_ns AS x FROM deployments "
                             "ORDER BY id)";
  EXPECT_EQ(code(journal().set_deployment_state("d3", DeploymentState::stopped, "", 5)),
            SQLITE_CONSTRAINT); // D6: every STOPPED has a reason
  EXPECT_EQ(code(journal().set_deployment_state("", DeploymentState::stopped, "OPERATOR_STOP", 5)),
            SQLITE_CONSTRAINT);
  EXPECT_EQ(query(states), "d1,active,-,2 d2,stopped,OPERATOR_STOP,4"); // failed writes: no change
  EXPECT_TRUE(journal().set_deployment_state("d1", DeploymentState::stopped, "OPERATOR_STOP", 6));
  EXPECT_TRUE(journal().set_deployment_state("d2", DeploymentState::active, "", 7));
  EXPECT_EQ(query(states), "d1,stopped,OPERATOR_STOP,6 d2,active,-,7");
}

TEST_F(JournalTest, EventsAppendOnly) {
  EXPECT_EQ(journal().append_event(5, "recovered_unknown", "order 1"), 1U);
  EXPECT_EQ(journal().append_event(5, "recovered_unknown", "order 1"), 2U); // never merged
  EXPECT_EQ(journal().append_event(3, "external_fill", "F1"), 3U);          // not by time
  EXPECT_EQ(code(journal().append_event(4, "", "F2")), SQLITE_CONSTRAINT);
  end_transaction();
  reopen();
  EXPECT_EQ(query("SELECT group_concat(x, ' ') FROM (SELECT id || ',' || at_ns || ',' || kind || "
                  "',' || detail AS x FROM events ORDER BY id)"),
            "1,5,recovered_unknown,order 1 2,5,recovered_unknown,order 1 3,3,external_fill,F1");
}

TEST_F(JournalTest, OperationStepsRoundTrip) {
  ASSERT_TRUE(journal().set_deployment_state("d1", DeploymentState::active, "", 1));
  EXPECT_EQ(journal().find_running(), std::nullopt);
  ASSERT_EQ(journal().create_operation("square_off", "d1", 10), 1U);
  ASSERT_EQ(journal().create_operation("square_off", "", 11), 2U); // v1's schema allows two
  const OperationStep infy{.bucket = bucket("NSE:INFY"), .state = "cancel", .deadline_ns = 100};
  const OperationStep tcs{.bucket = bucket("NSE:TCS"), .state = "close", .deadline_ns = 200};
  const OperationStep infy_done{.bucket = bucket("NSE:INFY"), .state = "done", .detail = "CLOSED"};
  EXPECT_TRUE(journal().set_operation_step(1, infy));
  EXPECT_TRUE(journal().set_operation_step(1, tcs));
  EXPECT_TRUE(journal().set_operation_step(2, infy_done)); // same bucket, another operation
  const OperationStep infy_wait{.bucket = bucket("NSE:INFY"), .state = "wait", .detail = "res 20"};
  EXPECT_TRUE(journal().set_operation_step(1, infy_wait)); // replaces all (deadline: none)
  EXPECT_EQ(code(journal().create_operation("", "d1", 12)), SQLITE_CONSTRAINT);
  EXPECT_EQ(code(journal().create_operation("square_off", "d9", 12)), SQLITE_CONSTRAINT_FOREIGNKEY);
  EXPECT_EQ(code(journal().update_operation(9, OperationState::complete, "")), SQLITE_NOTFOUND);
  EXPECT_EQ(code(journal().set_operation_step(9, tcs)), SQLITE_CONSTRAINT_FOREIGNKEY);
  EXPECT_EQ(code(journal().set_operation_step(1, {.bucket = bucket("NSE:SBIN"), .state = ""})),
            SQLITE_CONSTRAINT);
  end_transaction();
  reopen();
  EXPECT_EQ(code(journal().find_running()), SQLITE_CORRUPT); // two running: fail closed
  EXPECT_TRUE(journal().update_operation(2, OperationState::incomplete, "INCOMPLETE"));
  EXPECT_TRUE(journal().update_operation(1, OperationState::running, "cancelling"));
  const Operation first{.id = 1,
                        .kind = "square_off",
                        .deployment_id = "d1",
                        .created_ns = 10,
                        .detail = "cancelling",
                        .steps = {infy_wait, tcs}};
  EXPECT_EQ(journal().find_running(), first); // the one left running
  EXPECT_TRUE(journal().update_operation(1, OperationState::complete, "COMPLETE"));
  EXPECT_EQ(journal().find_running(), std::nullopt);
  EXPECT_EQ(code(journal().update_operation(1, OperationState::running, "")), SQLITE_NOTFOUND);
  EXPECT_EQ(code(journal().update_operation(2, OperationState::complete, "late")), SQLITE_NOTFOUND);
  EXPECT_EQ(code(journal().update_operation(1, OperationState::incomplete, "late")),
            SQLITE_NOTFOUND);
  EXPECT_EQ(query("SELECT group_concat(x, ' ') FROM (SELECT id || ',' || state || ',' || detail "
                  "AS x FROM operations ORDER BY id)"),
            "1,complete,COMPLETE 2,incomplete,INCOMPLETE");
  ASSERT_EQ(journal().create_operation("square_off", "", 12), 3U);
  EXPECT_EQ(journal().find_running(), (Operation{.id = 3, .kind = "square_off", .created_ns = 12}));
  EXPECT_TRUE(journal().update_operation(3, OperationState::complete, "COMPLETE"));
  ASSERT_TRUE(db().exec("UPDATE operations SET state = 'running' WHERE id = 1; "
                        "UPDATE operation_steps SET product = 'x' WHERE operation_id = 1"));
  EXPECT_EQ(code(journal().find_running()), SQLITE_CORRUPT);
}

TEST_F(JournalTest, LoadAllRoundTrip) {
  EXPECT_EQ(journal().load_all(), JournalState{});               // an empty database
  Order working = test::order_in(OrderStatus::partially_filled); // broker order id B1
  ASSERT_EQ(std::get<std::uint64_t>(journal().insert_order_intent("ACC", working).value()), 1U);
  working.engine_order_id = 1;
  working.revision = 4;
  working.params.price = price("1510.5"); // confirmed modify: current values, not as sent
  working.params.trigger = price("1500.1");
  working.resolved.quantity = Quantity(200);
  working.cancel_pending = true;
  ASSERT_TRUE(journal().update_order(working));
  Order exit = test::order_in(OrderStatus::pending_submit);
  exit.scope = "s2";
  exit.params.side = exit.resolved.side = Side::sell;
  exit.params.type = OrderType::market;
  exit.params.purpose = Purpose::close;
  exit.params.quantity = std::nullopt; // full-position exit
  exit.params.price = std::nullopt;
  ASSERT_EQ(std::get<std::uint64_t>(journal().insert_order_intent("ACC2", exit).value()), 2U);
  exit.engine_order_id = 2;
  exit.status = OrderStatus::rejected;
  exit.modify_pending = true; // cancel_unconfirmed stays false: the columns differ
  exit.reject_reason = "no margin";
  ASSERT_TRUE(journal().update_order(exit));
  const OrderAction modified{.engine_order_id = 1,
                             .scope = "s1",
                             .request_key = RequestKey::parse("m1"),
                             .quantity = Quantity(200),
                             .price = price("1520.5"),
                             .trigger = price("1510.25"),
                             .status = ActionStatus::confirmed};
  ASSERT_EQ(std::get<std::uint64_t>(journal().insert_order_action(modified).value()), 1U);
  ASSERT_EQ(std::get<std::uint64_t>(journal().insert_order_action(cancel(1)).value()), 2U);
  ASSERT_TRUE(journal().update_order_action(2, ActionStatus::unknown, "no answer"));
  OrderAction cancelled = cancel(1);
  cancelled.status = ActionStatus::unknown;
  FillRecord over = record(1, 30);
  over.fill.broker_fill_id = "F2";
  over.overfill = true;
  FillRecord external = record(std::nullopt, 5, Side::sell);
  external.fill.broker_fill_id = "F3";
  for (const FillRecord &r : {record(1), over, external}) {
    ASSERT_EQ(journal().insert_fill(r), FillInsert::inserted);
  }
  working.fills = {{"F1", {Quantity(40), Side::buy}}, {"F2", {Quantity(30), Side::buy}}};
  working.filled = Quantity(70);
  ASSERT_EQ(journal().set_bucket_ambiguous(bucket("NSE:TCS"), "EXTERNAL_FILL", 10), true);
  ASSERT_EQ(journal().set_bucket_ambiguous(bucket("NSE:INFY"), "OVERFILL", 11), true);
  ASSERT_TRUE(
      db().exec("INSERT INTO buckets VALUES ('ACC', 'NSE:SBIN', 'intraday', 0, NULL, NULL)"));
  ASSERT_TRUE(journal().set_deployment_state("d2", DeploymentState::active, "", 2));
  ASSERT_TRUE(journal().set_deployment_state("d1", DeploymentState::stopped, "OPERATOR_STOP", 1));
  ASSERT_EQ(journal().create_operation("square_off", "d1", 20), 1U);
  ASSERT_TRUE(journal().update_operation(1, OperationState::incomplete, "INCOMPLETE"));
  ASSERT_EQ(journal().create_operation("square_off", "d2", 30), 2U);
  const Operation running{.id = 2,
                          .kind = "square_off",
                          .deployment_id = "d2",
                          .created_ns = 30,
                          .steps = {{.bucket = bucket("NSE:INFY"), .state = "cancel"},
                                    {.bucket = bucket("NSE:TCS"), .state = "close"}}};
  for (const OperationStep &s : running.steps) {
    ASSERT_TRUE(journal().set_operation_step(2, s));
  }
  end_transaction();
  reopen();
  JournalState expected{
      .orders = {{.account = "ACC", .order = working}, {.account = "ACC2", .order = exit}},
      .actions = {{.id = 1, .action = modified},
                  {.id = 2, .action = cancelled, .reject_reason = "no answer"}},
      .fills = {record(1), over, external},
      .ambiguous = {{.bucket = bucket("NSE:INFY"), .reason = "OVERFILL", .since_ns = 11},
                    {.bucket = bucket("NSE:TCS"), .reason = "EXTERNAL_FILL", .since_ns = 10}},
      .platform_nets = {{bucket("NSE:INFY"), Quantity(70)}},
      .deployments = {{.id = "d1",
                       .state = DeploymentState::stopped,
                       .reason = "OPERATOR_STOP",
                       .updated_ns = 1},
                      {.id = "d2", .state = DeploymentState::active, .updated_ns = 2}},
      .running = running};
  EXPECT_EQ(journal().load_all(), expected);
  ASSERT_TRUE(journal().update_operation(2, OperationState::complete, "COMPLETE"));
  expected.running.reset(); // none running
  EXPECT_EQ(journal().load_all(), expected);
}

TEST_F(JournalTest, LoadAllFailsClosedOnACorruptValue) {
  ASSERT_EQ(std::get<std::uint64_t>(order("k1", price("1500"))), 1U);
  ASSERT_EQ(std::get<std::uint64_t>(modify(1, "m1", 200)), 1U);
  ASSERT_EQ(fill(1), FillInsert::inserted);
  ASSERT_EQ(fill_with(1, [](FillRecord &r) { r.fill.broker_fill_id = "F2"; }),
            FillInsert::inserted);
  ASSERT_EQ(journal().set_bucket_ambiguous(bucket("NSE:TCS"), "OVERFILL", 1), true);
  ASSERT_TRUE(journal().set_deployment_state("d1", DeploymentState::active, "", 1));
  ASSERT_EQ(journal().create_operation("square_off", "d1", 2), 1U);
  ASSERT_TRUE(journal().set_operation_step(1, {.bucket = bucket("NSE:TCS"), .state = "close"}));
  ASSERT_TRUE(journal().load_all());
  ASSERT_TRUE(db().exec("PRAGMA ignore_check_constraints = 1")); // to store bad enum names
  for (const char *corrupt :
       {"UPDATE orders SET side = 'short'",
        "UPDATE orders SET status = 'open'",
        "UPDATE orders SET current_price = '1..5'",
        "UPDATE orders SET request_key = ''",
        "UPDATE orders SET order_type = 'stop'",
        "UPDATE orders SET purpose = 'hedge'",
        "UPDATE orders SET current_trigger = 'x'",
        "UPDATE orders SET instrument = 'INFY'",
        "UPDATE orders SET quantity = 0",
        "UPDATE orders SET resolved_quantity = 0",
        "UPDATE orders SET cancel_pending = 2",
        "UPDATE orders SET cancel_unconfirmed = -1",
        "UPDATE orders SET modify_pending = 2",
        "UPDATE orders SET revision = -1",
        "UPDATE order_actions SET kind = 'amend'",
        "UPDATE order_actions SET status = 'done'",
        "UPDATE order_actions SET request_key = ''",
        "UPDATE order_actions SET price = 'x'",
        "UPDATE order_actions SET quantity = 0",
        "UPDATE fills SET instrument = 'INFY'",
        "UPDATE fills SET price = 'x'",
        "UPDATE fills SET side = 'sell'", // side != order's
        "UPDATE fills SET product = 'cnc'",
        "UPDATE fills SET quantity = 0",
        "UPDATE fills SET overfill = 2",
        "UPDATE fills SET account = 'ACC2'", // bucket != order's
        "UPDATE fills SET instrument = 'NSE:TCS'",
        "UPDATE fills SET product = 'delivery'",
        "UPDATE orders SET product = 'delivery'",
        "PRAGMA defer_foreign_keys = ON; UPDATE fills SET engine_order_id = 99", // no order
        "UPDATE fills SET broker = 'b' || id, broker_fill_id = 'F1'", // one fill id twice
        "UPDATE fills SET quantity = 9223372036854775807",            // filled overflows
        "UPDATE buckets SET product = 'cnc'",
        "UPDATE buckets SET ambiguous = 2",
        "UPDATE buckets SET reason = NULL",
        "UPDATE buckets SET since_ns = NULL",
        "UPDATE deployments SET state = 'paused'",
        "UPDATE deployments SET state = 'stopped'", // D6: no reason
        "UPDATE operation_steps SET product = 'x'",
        "UPDATE operations SET state = 'runnin'",
        "UPDATE operations SET kind = ''",
        "UPDATE operation_steps SET state = ''",
        "UPDATE operations SET deployment_id = NULL; UPDATE deployments SET id = ''"}) {
    ASSERT_TRUE(db().exec(std::string{"SAVEPOINT c; "} + corrupt));
    EXPECT_EQ(code(journal().load_all()), SQLITE_CORRUPT) << corrupt;
    ASSERT_TRUE(db().exec("ROLLBACK TO c; RELEASE c; PRAGMA defer_foreign_keys = OFF"));
  }
  EXPECT_TRUE(journal().load_all());
  end_transaction();
  EXPECT_EQ(code(journal().load_all()), SQLITE_MISUSE); // reads in the caller's Transaction
}

} // namespace
