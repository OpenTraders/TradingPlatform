// The fake broker's durable state (IMPL-244): the atomic file and the JSON (fake_state.proto).
#include "tp/adapters/fake/fake_state.hpp"

#include "fake_state.pb.h"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_broker.hpp"
#include "tp/adapters/fake/fake_faults.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/ipc/fd.hpp"

#include <absl/status/status.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <google/protobuf/util/json_util.h>
#include <ios>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>

namespace tp::adapters::fake {
namespace {

std::unexpected<std::string> failure(std::string_view what, const std::string &path) {
  return std::unexpected(std::string(what) + " " + path + ": " +
                         std::error_code(errno, std::generic_category()).message());
}

namespace pb = tp::fake::v1;
using domain::Decimal;
using domain::Quantity;

constexpr std::uint32_t kStateVersion = 1;

// A proto optional field: its value if has, else nullopt.
template <class T> std::optional<T> maybe(bool has, const T &value) {
  return has ? std::optional(value) : std::nullopt;
}

// A conversion from the file throws std::runtime_error; load_state reports it.
domain::InstrumentId instrument(const std::string &text) {
  auto id = domain::InstrumentId::parse(text);
  if (!id) {
    throw std::runtime_error("invalid instrument " + text);
  }
  return *std::move(id);
}

void put(pb::Tick &out, const Tick &from) {
  out.set_instrument(from.instrument.value());
  out.set_last_price(from.last_price.scaled());
  out.set_provider_ns(from.provider_ns);
}

Tick get(const pb::Tick &from) {
  return {.instrument = instrument(from.instrument()),
          .last_price = Decimal::from_scaled(from.last_price()),
          .provider_ns = from.provider_ns()};
}

void put(pb::Faults &out, const FaultPlan &from) {
  out.set_lose_next_ack(from.lose_next_ack);
  out.set_reject_next(from.reject_next);
  out.set_lose_next_cancel_ack(from.lose_next_cancel_ack);
  out.set_lose_next_modify_ack(from.lose_next_modify_ack);
  out.set_duplicate_next_events(from.duplicate_next_events);
  out.set_delay_ns(from.delay_ns);
  out.set_deliver_fill_before_ack(from.deliver_fill_before_ack);
  out.set_stale_update_after_terminal(from.stale_update_after_terminal);
  out.set_deliver_position_before_fill(from.deliver_position_before_fill);
  out.set_fill_during_cancel(from.fill_during_cancel);
  out.set_overfill_next(from.overfill_next);
  out.set_resync_without_positions(from.resync_without_positions);
}

FaultPlan get(const pb::Faults &from) {
  return {.lose_next_ack = from.lose_next_ack(),
          .reject_next = from.reject_next(),
          .lose_next_cancel_ack = from.lose_next_cancel_ack(),
          .lose_next_modify_ack = from.lose_next_modify_ack(),
          .duplicate_next_events = from.duplicate_next_events(),
          .delay_ns = from.delay_ns(),
          .deliver_fill_before_ack = from.deliver_fill_before_ack(),
          .stale_update_after_terminal = from.stale_update_after_terminal(),
          .deliver_position_before_fill = from.deliver_position_before_fill(),
          .fill_during_cancel = from.fill_during_cancel(),
          .overfill_next = from.overfill_next(),
          .resync_without_positions = from.resync_without_positions()};
}

// The fake's own enum from the file: a value out of [first, last] is corrupt.
template <class Enum> Enum to(std::int32_t value, Enum first, Enum last) {
  if (value < std::to_underlying(first) || value > std::to_underlying(last)) {
    throw std::runtime_error("enum value " + std::to_string(value) + " out of range");
  }
  return static_cast<Enum>(value);
}
// A domain enum by its to_string name (parsed by domain::parse_*); another name is corrupt.
template <class Enum> Enum named(std::optional<Enum> parsed, const char *what) {
  if (!parsed) {
    throw std::runtime_error(std::string("invalid ") + what);
  }
  return *parsed;
}

void put(pb::Bucket &out, const domain::BucketKey &from) {
  out.set_account(from.account);
  out.set_instrument(from.instrument.value());
  out.set_product(domain::to_string(from.product));
}

domain::BucketKey get(const pb::Bucket &from) {
  return {.account = from.account(),
          .instrument = instrument(from.instrument()),
          .product = named(domain::parse_product(from.product()), "product")};
}

void put(pb::Terms &out, const OrderTerms &from) {
  if (from.quantity) {
    out.set_quantity(from.quantity->units());
  }
  if (from.price) {
    out.set_price(from.price->scaled());
  }
  if (from.trigger) {
    out.set_trigger(from.trigger->scaled());
  }
}

OrderTerms get(const pb::Terms &from) {
  return {.quantity = maybe(from.has_quantity(), Quantity(from.quantity())),
          .price = maybe(from.has_price(), Decimal::from_scaled(from.price())),
          .trigger = maybe(from.has_trigger(), Decimal::from_scaled(from.trigger()))};
}

void put(pb::Request &out, const SubmitRequest &from) {
  const domain::OrderParams &params = from.params;
  out.set_engine_order_id(from.engine_order_id);
  out.set_tag(from.tag);
  out.set_instrument(params.instrument.value());
  out.set_product(domain::to_string(params.product));
  out.set_side(domain::to_string(params.side));
  out.set_type(domain::to_string(params.type));
  out.set_purpose(domain::to_string(params.purpose));
  put(*out.mutable_terms(),
      {.quantity = params.quantity, .price = params.price, .trigger = params.trigger});
  out.set_resolved_side(domain::to_string(from.resolved.side));
  out.set_resolved_quantity(from.resolved.quantity.units());
}

SubmitRequest get(const pb::Request &from) {
  const OrderTerms terms = get(from.terms());
  return {.engine_order_id = from.engine_order_id(),
          .tag = from.tag(),
          .params = {.instrument = instrument(from.instrument()),
                     .product = named(domain::parse_product(from.product()), "product"),
                     .side = named(domain::parse_side(from.side()), "side"),
                     .type = named(domain::parse_order_type(from.type()), "order type"),
                     .purpose = named(domain::parse_purpose(from.purpose()), "purpose"),
                     .quantity = terms.quantity,
                     .price = terms.price,
                     .trigger = terms.trigger},
          .resolved = {.side = named(domain::parse_side(from.resolved_side()), "side"),
                       .quantity = Quantity(from.resolved_quantity())}};
}

void put(pb::Update &out, const OrderUpdate &from) {
  if (from.tag) {
    out.set_tag(*from.tag);
  }
  out.set_broker_order_id(from.update.broker_order_id);
  out.set_status(domain::to_string(from.update.status));
  out.set_filled(from.update.filled.units());
  if (from.update.reject_reason) {
    out.set_reject_reason(*from.update.reject_reason);
  }
  put(*out.mutable_terms(), from.terms);
  out.set_provider_ns(from.provider_ns);
}

OrderUpdate get(const pb::Update &from) {
  return {.tag = maybe(from.has_tag(), from.tag()),
          .update = {.broker_order_id = from.broker_order_id(),
                     .status = named(domain::parse_order_status(from.status()), "order status"),
                     .filled = Quantity(from.filled()),
                     .reject_reason = maybe(from.has_reject_reason(), from.reject_reason())},
          .terms = get(from.terms()),
          .provider_ns = from.provider_ns()};
}

void put(pb::Fill &out, const BrokerFill &from) {
  if (from.broker_order_id) {
    out.set_broker_order_id(*from.broker_order_id);
  }
  if (from.tag) {
    out.set_tag(*from.tag);
  }
  put(*out.mutable_bucket(), from.bucket);
  out.set_broker_fill_id(from.fill.broker_fill_id);
  out.set_side(domain::to_string(from.fill.side));
  out.set_quantity(from.fill.quantity.units());
  out.set_price(from.fill.price.scaled());
  out.set_provider_ns(from.fill.provider_ns);
}

BrokerFill get(const pb::Fill &from) {
  return {.broker_order_id = maybe(from.has_broker_order_id(), from.broker_order_id()),
          .tag = maybe(from.has_tag(), from.tag()),
          .bucket = get(from.bucket()),
          .fill = {.broker_fill_id = from.broker_fill_id(),
                   .side = named(domain::parse_side(from.side()), "side"),
                   .quantity = Quantity(from.quantity()),
                   .price = Decimal::from_scaled(from.price()),
                   .provider_ns = from.provider_ns()}};
}

void put(pb::Position &out, const AccountPosition &from) {
  put(*out.mutable_bucket(), from.bucket);
  out.set_net(from.net.units());
  out.set_provider_ns(from.provider_ns);
}

AccountPosition get(const pb::Position &from) {
  return {
      .bucket = get(from.bucket()), .net = Quantity(from.net()), .provider_ns = from.provider_ns()};
}

void put(pb::Answer &out, std::uint64_t id, const std::string &text, bool accepted) {
  out.set_id(id);
  out.set_text(text);
  out.set_accepted(accepted);
}

template <class Result> Result result(const pb::Answer &from) {
  return {.action_id = from.id(), .accepted = from.accepted(), .reason = from.text()};
}

void put(pb::Event &out, const SubmitAccepted &from) {
  put(*out.mutable_submit_accepted(), from.engine_order_id, from.broker_order_id, true);
}
void put(pb::Event &out, const SubmitRejected &from) {
  put(*out.mutable_submit_rejected(), from.engine_order_id, from.reason, false);
}
void put(pb::Event &out, const ModifyResult &from) {
  put(*out.mutable_modify_result(), from.action_id, from.reason, from.accepted);
}
void put(pb::Event &out, const CancelResult &from) {
  put(*out.mutable_cancel_result(), from.action_id, from.reason, from.accepted);
}
void put(pb::Event &out, const OrderUpdate &from) { put(*out.mutable_update(), from); }
void put(pb::Event &out, const BrokerFill &from) { put(*out.mutable_fill(), from); }
void put(pb::Event &out, const AccountPosition &from) { put(*out.mutable_position(), from); }
void put(pb::Event &out, const Tick &from) { put(*out.mutable_tick(), from); }

BrokerEvent get(const pb::Event &from) {
  switch (from.kind_case()) {
  case pb::Event::kSubmitAccepted:
    return SubmitAccepted{.engine_order_id = from.submit_accepted().id(),
                          .broker_order_id = from.submit_accepted().text()};
  case pb::Event::kSubmitRejected:
    return SubmitRejected{.engine_order_id = from.submit_rejected().id(),
                          .reason = from.submit_rejected().text()};
  case pb::Event::kModifyResult:
    return result<ModifyResult>(from.modify_result());
  case pb::Event::kCancelResult:
    return result<CancelResult>(from.cancel_result());
  case pb::Event::kUpdate:
    return get(from.update());
  case pb::Event::kFill:
    return get(from.fill());
  case pb::Event::kPosition:
    return get(from.position());
  case pb::Event::kTick:
    return get(from.tick());
  case pb::Event::KIND_NOT_SET:
    break;
  }
  throw std::runtime_error("event of no kind");
}

} // namespace

std::expected<void, std::string> write_file_atomically(const std::string &path,
                                                       std::string_view contents) {
  // One writer assumed: the engine holds the runtime-dir lock, so no other process writes here.
  const std::string temp = path + ".tmp";
  {
    // A leftover .tmp (or a symlink planted there) goes first, so the new one is ours, mode 0600.
    if (::unlink(temp.c_str()) != 0 && errno != ENOENT) {
      return failure("cannot remove", temp);
    }
    constexpr int kFlags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open's mode argument
    const ipc::Fd file(::open(temp.c_str(), kFlags, 0600));
    if (!file.valid()) {
      return failure("cannot create", temp);
    }
    while (!contents.empty()) {
      const ssize_t written = ::write(file.get(), contents.data(), contents.size());
      if (written < 0 && errno != EINTR) {
        return failure("cannot write", temp);
      }
      contents.remove_prefix(written < 0 ? 0 : static_cast<std::size_t>(written));
    }
    if (::fsync(file.get()) != 0) {
      return failure("cannot sync", temp);
    }
  }
  if (std::rename(temp.c_str(), path.c_str()) != 0) {
    return failure("cannot rename over", path);
  }
  const std::filesystem::path parent = std::filesystem::path(path).parent_path();
  const std::string dir = parent.empty() ? "." : parent.string();
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open
  const ipc::Fd directory(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (!directory.valid() || ::fsync(directory.get()) != 0) {
    return failure("cannot sync directory", dir);
  }
  return {};
}

std::expected<std::optional<std::string>, std::string> read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (errno == ENOENT) {
      return std::nullopt;
    }
    return failure("cannot open", path);
  }
  std::string contents{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  if (in.bad()) {
    return failure("cannot read", path);
  }
  return contents;
}

std::expected<std::unique_ptr<FakeBroker>, std::string>
FakeBroker::open(Clock &clock, std::string account, Options options, std::string state_path) {
  auto broker = std::make_unique<FakeBroker>(clock, std::move(account), options);
  const auto file = read_file(state_path);
  if (!file) {
    return std::unexpected(file.error());
  }
  if (file->has_value()) {
    if (auto loaded = broker->load_state(**file); !loaded) {
      return std::unexpected("fake state " + state_path + ": " + loaded.error());
    }
  }
  broker->path_ = std::move(state_path);
  if (auto saved = broker->save(); !saved) {
    return std::unexpected(saved.error());
  }
  return broker;
}

void FakeBroker::persist() noexcept {
  try { // a fake that cannot keep its state must not go on
    if (const auto saved = path_.empty() ? std::expected<void, std::string>() : save(); !saved) {
      std::cerr << "fake broker: cannot save its state: " << saved.error() << '\n';
      std::abort();
    }
  } catch (...) { // out of memory
    std::abort();
  }
}

std::expected<void, std::string> FakeBroker::save() const {
  pb::FakeState state;
  state.set_version(kStateVersion);
  state.set_now_ns(now_);
  state.set_rng(rng_);
  if (next_tick_) {
    state.set_next_tick_ns(*next_tick_);
  }
  state.set_received_submits(status_.received_submits);
  state.set_received_cancels(status_.received_cancels);
  state.set_received_modifies(status_.received_modifies);
  put(*state.mutable_faults(), faults_);
  for (const auto &[tag, count] : by_tag_) {
    pb::Count &out = *state.add_by_tag();
    out.set_tag(tag);
    out.set_count(count);
  }
  for (const auto &[id, price] : prices_) {
    put(*state.add_prices(), Tick{.instrument = id, .last_price = price});
  }
  for (const Order &entry : book_) {
    pb::Order &order = *state.add_book();
    put(*order.mutable_request(), entry.request);
    order.set_stage(std::to_underlying(entry.stage));
    order.set_decided(entry.decided.units());
    order.set_fills(entry.fills);
    order.set_price(entry.price.scaled());
    order.set_answered(entry.answered);
    if (entry.last_returned) {
      put(*order.mutable_last_returned(), *entry.last_returned);
    }
    for (const BrokerFill &fill : entry.returned_fills) {
      put(*order.add_returned_fills(), fill);
    }
  }
  for (const auto &[due, queued] : queue_) {
    pb::Queued &out = *state.add_queue();
    out.set_due_ns(due);
    std::visit([&out](const auto &event) { put(*out.mutable_event(), event); }, queued.event);
    if (queued.order) {
      out.set_order(*queued.order);
    }
    out.set_lost(queued.lost);
    out.set_replay(queued.replay);
  }
  for (const auto &[bucket, position] : positions_) {
    put(*state.add_positions(), position);
  }
  for (const BrokerFill &fill : external_fills_) {
    put(*state.add_external_fills(), fill);
  }
  state.set_externals(externals_);
  state.set_tick_interval_ns(tick_interval_ns_);
  std::string json;
  google::protobuf::util::JsonPrintOptions options;
  options.add_whitespace = true;
  options.preserve_proto_field_names = true;
  if (const absl::Status printed =
          google::protobuf::util::MessageToJsonString(state, &json, options);
      !printed.ok()) {
    return std::unexpected("cannot print the state: " + std::string(printed.message()));
  }
  return write_file_atomically(path_, json);
}

std::expected<void, std::string> FakeBroker::load_state(const std::string &json) {
  pb::FakeState state;
  const auto parse = [&json, &state](const google::protobuf::util::JsonParseOptions &options)
      -> std::expected<void, std::string> {
    state.Clear();
    if (const absl::Status parsed =
            google::protobuf::util::JsonStringToMessage(json, &state, options);
        !parsed.ok()) {
      return std::unexpected("unreadable: " + std::string(parsed.message()));
    }
    return {};
  };
  google::protobuf::util::JsonParseOptions lenient; // a later version's fields: report its version
  lenient.ignore_unknown_fields = true;
  if (auto parsed = parse(lenient); !parsed) {
    return parsed;
  }
  if (state.version() != kStateVersion) {
    return std::unexpected("version " + std::to_string(state.version()) + ", this build reads " +
                           std::to_string(kStateVersion));
  }
  if (auto parsed = parse({}); !parsed) {
    return parsed;
  }
  if (state.tick_interval_ns() != tick_interval_ns_) { // the walk's state is for its interval
    return std::unexpected("made with tick_interval_ns " +
                           std::to_string(state.tick_interval_ns()) + ", opened with " +
                           std::to_string(tick_interval_ns_));
  }
  try {
    now_ = state.now_ns();
    rng_ = state.rng();
    next_tick_ = maybe(state.has_next_tick_ns(), state.next_tick_ns());
    status_ = {.received_submits = state.received_submits(),
               .received_cancels = state.received_cancels(),
               .received_modifies = state.received_modifies()};
    faults_ = get(state.faults());
    for (const pb::Count &count : state.by_tag()) {
      by_tag_.emplace(count.tag(), count.count());
    }
    prices_.clear(); // the walk's start prices
    for (const pb::Tick &price : state.prices()) {
      const Tick loaded = get(price);
      prices_.insert_or_assign(loaded.instrument, loaded.last_price);
    }
    for (const pb::Order &order : state.book()) {
      Order &entry = book_.emplace_back(Order{
          .request = get(order.request()),
          .stage = to(order.stage(), Stage::working, Stage::closed),
          .decided = Quantity(order.decided()),
          .fills = order.fills(),
          .price = Decimal::from_scaled(order.price()),
          .answered = order.answered(),
          .last_returned = order.has_last_returned() ? std::optional(get(order.last_returned()))
                                                     : std::nullopt});
      for (const pb::Fill &fill : order.returned_fills()) {
        entry.returned_fills.push_back(get(fill));
      }
    }
    for (const pb::Position &position : state.positions()) {
      AccountPosition loaded = get(position);
      positions_.insert_or_assign(loaded.bucket, std::move(loaded));
    }
    for (const pb::Queued &queued : state.queue()) {
      if (queued.has_order() && queued.order() >= book_.size()) {
        throw std::runtime_error("queued event of no order");
      }
      BrokerEvent event = get(queued.event());
      // poll returns a replayed position's bucket's.
      const auto *position = std::get_if<AccountPosition>(&event);
      if (position != nullptr && queued.replay() && !positions_.contains(position->bucket)) {
        throw std::runtime_error("queued position of no bucket");
      }
      queue(queued.due_ns(), std::move(event),
            maybe<std::size_t>(queued.has_order(), queued.order()), queued.lost())
          ->second.replay = queued.replay();
    }
    for (const pb::Fill &fill : state.external_fills()) {
      external_fills_.push_back(get(fill));
    }
    externals_ = state.externals();
  } catch (const std::runtime_error &error) {
    return std::unexpected(std::string("corrupt: ") + error.what());
  }
  return {};
}

} // namespace tp::adapters::fake
