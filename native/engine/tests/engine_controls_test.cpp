#include "engine_fixture.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"

#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;

// Fixture: d1 is ACTIVE; buy_infy is strategy s1 of d1.
class EngineControlsTest : public tp::engine::test::EngineTest {
protected:
  static SubmitCommand buy_for(std::string_view deployment, SubmitCommand buy = buy_infy()) {
    buy.deployment_id = deployment;
    return buy;
  }
  std::string deployments() { // id state reason, by id
    return query("SELECT group_concat(id || ' ' || state || ' ' || coalesce(reason, '-'), ', ') "
                 "FROM deployments");
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
TEST_F(EngineControlsTest, StartThenStrategyOrdersAccepted) {
  ASSERT_TRUE(engine().stop_algo());
  EXPECT_EQ(engine().start("d2").value().state, DeploymentState::active);
  EXPECT_EQ(deployments(), "d1 stopped OPERATOR_STOP, d2 active -");
  EXPECT_EQ(events(), "algo_stopped d1, algo_started d2");
  EXPECT_EQ(engine().admit("d2"), std::nullopt); // its Hello
  EXPECT_EQ(submit(buy_for("d2")), std::nullopt);
  EXPECT_EQ(code(submit(buy_for("d1", buy_infy("k2")))), RejectCode::algo_stopped);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineControlsTest, NotStartedWithoutStart) {
  EXPECT_EQ(code(engine().admit("d9")), RejectCode::not_started);
  EXPECT_EQ(code(submit(buy_for("d9"))), RejectCode::not_started);
  EXPECT_EQ(code(engine().stop_algo("d9")), RejectCode::not_started);
  EXPECT_EQ(deployments(), "d1 active -"); // d9 not created
  SubmitCommand square_off = buy_for("");
  square_off.scope = kOperatorScope; // operator orders are not gated
  EXPECT_EQ(submit(square_off), std::nullopt);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineControlsTest, StopRejectsStrategyKeepsWorkingOrders) {
  EXPECT_EQ(submit(buy_infy("k1")), std::nullopt);
  engine().tick(1'100);
  ASSERT_TRUE(clock().set(5'000));
  const DeploymentResult stopped = engine().stop_algo();
  EXPECT_EQ(stopped, (Deployment{.id = "d1",
                                 .state = DeploymentState::stopped,
                                 .reason = "OPERATOR_STOP",
                                 .updated_ns = 5'000}));
  EXPECT_EQ(engine().stop_algo("d1"), stopped); // idempotent: unchanged, no event
  EXPECT_EQ(sink().stopped(), std::vector{stopped.value()});
  EXPECT_EQ(kinds(), "order_intent order_working algo_stopped");
  EXPECT_EQ(code(submit(buy_infy("k2"))), RejectCode::algo_stopped);
  EXPECT_EQ(code(engine().admit("d1")), RejectCode::not_started); // a new Hello
  EXPECT_EQ(query("SELECT status FROM orders"), "working");       // nothing cancelled
  EXPECT_EQ(spy().fake_status()->received_cancels, 0U);
}

TEST_F(EngineControlsTest, StopSurvivesRestart) {
  ASSERT_TRUE(engine().stop_algo());
  reopen();
  EXPECT_EQ(code(submit(buy_infy("k1"))), RejectCode::algo_stopped);
  EXPECT_EQ(code(engine().stop_algo()), RejectCode::not_started); // none ACTIVE
  EXPECT_EQ(engine().start("d1").value().reason, "");             // the deliberate restart
  EXPECT_EQ(deployments(), "d1 active -");
  EXPECT_EQ(submit(buy_infy("k1")), std::nullopt);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineControlsTest, StartRefusals) {
  EXPECT_EQ(code(engine().start("d2")), RejectCode::deployment_active);
  EXPECT_EQ(code(engine().start("bad id")), RejectCode::invalid_argument);
  EXPECT_EQ(code(engine().start(kOperatorScope)), RejectCode::invalid_argument); // reserved
  EXPECT_EQ(code(engine().stop_algo("bad id")), RejectCode::invalid_argument);
  EXPECT_EQ(engine().start("d1").value().updated_ns, 0); // the ACTIVE one: unchanged
  EXPECT_EQ(deployments(), "d1 active -");
  EXPECT_EQ(kinds(), "");
}

TEST_F(EngineControlsTest, CommitFailureChangesNothing) {
  ASSERT_TRUE(fail("no_event", "BEFORE INSERT ON events"));
  EXPECT_EQ(code(engine().stop_algo()), RejectCode::internal);
  EXPECT_EQ(engine().admit("d1"), std::nullopt); // still ACTIVE
  EXPECT_TRUE(sink().stopped().empty());
  EXPECT_EQ(deployments(), "d1 active -");
  ASSERT_TRUE(db().exec("DROP TRIGGER no_event"));
  ASSERT_TRUE(engine().stop_algo());
  ASSERT_TRUE(fail("no_event", "BEFORE INSERT ON events"));
  EXPECT_EQ(code(engine().start("d2")), RejectCode::internal);
  EXPECT_EQ(code(submit(buy_for("d2"))), RejectCode::not_started);
  EXPECT_EQ(code(submit(buy_infy("k2"))), RejectCode::algo_stopped); // d1
  EXPECT_EQ(deployments(), "d1 stopped OPERATOR_STOP");
  EXPECT_EQ(events(), "algo_stopped d1");
  EXPECT_EQ(sink().stopped().size(), 1U);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
