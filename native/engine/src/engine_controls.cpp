#include "tp/domain/ids.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tp::engine {

DeploymentResult Engine::start(std::string_view deployment_id) {
  using enum domain::RejectCode;
  if (!domain::is_valid_id(deployment_id) || deployment_id == kOperatorScope) { // reserved
    return refuse(invalid_argument, "bad deployment_id");
  }
  if (running_) {
    return refuse(square_off_running);
  }
  if (const auto found = active(); found != deployments_.end()) {
    return found->first == deployment_id
               ? DeploymentResult{found->second}
               : refuse(deployment_active, std::format("{} is active", found->first));
  }
  return save({.id = std::string{deployment_id}, .state = DeploymentState::active}, "algo_started");
}

DeploymentResult Engine::stop_algo(std::string_view deployment_id) {
  if (!deployment_id.empty() && !domain::is_valid_id(deployment_id)) {
    return refuse(domain::RejectCode::invalid_argument, "bad deployment_id");
  }
  const auto found = deployment_id.empty() ? active() : deployments_.find(deployment_id);
  if (found == deployments_.end()) {
    return refuse(domain::RejectCode::not_started);
  }
  if (found->second.state == DeploymentState::stopped) {
    return found->second; // idempotent (ADR-0007)
  }
  return save({.id = found->first, .state = DeploymentState::stopped, .reason = "OPERATOR_STOP"},
              "algo_stopped");
}

std::optional<Rejection> Engine::admit(std::string_view deployment_id) const {
  const auto found = deployments_.find(deployment_id);
  if (found == deployments_.end() || found->second.state != DeploymentState::active) {
    return Rejection{.code = domain::RejectCode::not_started, .message = {}};
  }
  return std::nullopt;
}

std::optional<Rejection> Engine::gate(std::string_view scope,
                                      const std::string &deployment_id) const {
  if (scope == kOperatorScope) { // reserved: the session must never map a client to it
    return std::nullopt;
  }
  const auto found = deployments_.find(deployment_id);
  if (found == deployments_.end()) {
    return Rejection{.code = domain::RejectCode::not_started, .message = {}};
  }
  if (found->second.state == DeploymentState::stopped) {
    return Rejection{.code = domain::RejectCode::algo_stopped, .message = {}};
  }
  return std::nullopt;
}

std::map<std::string, Deployment, std::less<>>::const_iterator Engine::active() const {
  return std::ranges::find_if(deployments_, [](const auto &entry) {
    return entry.second.state == DeploymentState::active;
  });
}

DeploymentResult Engine::save(Deployment deployment, std::string_view kind) {
  auto committed = journal_->begin().and_then([&](store::Transaction &&tx) {
    return record(deployment, kind).and_then([&] { return std::move(tx).commit(); });
  });
  if (!committed) {
    return refuse(domain::RejectCode::internal, committed.error().message);
  }
  keep(deployment);
  return deployment;
}

void Engine::keep(const Deployment &deployment) {
  deployments_.insert_or_assign(deployment.id, deployment);
  if (deployment.state == DeploymentState::stopped) { // one stop path: Stop algo and Square off
    sink_->on_algo_stopped(deployment);
  }
}

store::Result<void> Engine::record(Deployment &deployment, std::string_view kind) {
  deployment.updated_ns = clock_->now_ns();
  return journal_
      ->set_deployment_state(deployment.id, deployment.state, deployment.reason,
                             deployment.updated_ns)
      .and_then([&] { return journal_->append_event(deployment.updated_ns, kind, deployment.id); })
      .transform([](std::uint64_t /*event*/) {});
}

} // namespace tp::engine
