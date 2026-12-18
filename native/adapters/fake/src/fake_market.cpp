// The fake broker's market: prices, the seeded tick walk and set_price (IMPL-243).
#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_broker.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace tp::adapters::fake {
namespace {

// splitmix64 (Steele, Lea, Flood 2014): the same output on every compiler and standard library.
std::uint64_t splitmix64(std::uint64_t &state) {
  std::uint64_t z = (state += 0x9E37'79B9'7F4A'7C15U);
  z = (z ^ (z >> 30U)) * 0xBF58'476D'1CE4'E5B9U;
  z = (z ^ (z >> 27U)) * 0x94D0'49BB'1331'11EBU;
  return z ^ (z >> 31U);
}

} // namespace

void FakeBroker::start_market() {
  if (tick_interval_ns_ == 0) {
    return;
  }
  const auto start = [this](std::string_view id, std::int64_t scaled) {
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): constant, valid ids
    prices_.insert_or_assign(domain::InstrumentId::parse(id).value(),
                             domain::Decimal::from_scaled(scaled));
  };
  start("NSE:INFY", 15'000'000);           // 1500.00
  start("NSE:TCS", 35'000'000);            // 3500.00
  start("NFO:NIFTY26NOVFUT", 240'000'000); // 24000.0
  next_tick_ = deadline_after(now_, tick_interval_ns_);
}

std::int64_t FakeBroker::observe(std::int64_t t) {
  now_ = std::max(now_, t);
  if (tick_interval_ns_ == 0) { // no walk: never divide by the interval or tick
    return now_;
  }
  if (next_tick_ && is_due(*next_tick_, now_)) { // skip ahead to the last kMaxTickBurst ticks due
    const auto interval = static_cast<std::uint64_t>(tick_interval_ns_);
    const auto first = static_cast<std::uint64_t>(*next_tick_);
    const std::uint64_t due = ((static_cast<std::uint64_t>(now_) - first) / interval) + 1;
    const auto burst = static_cast<std::uint64_t>(kMaxTickBurst);
    const std::uint64_t skipped = due > burst ? due - burst : 0;
    next_tick_ = static_cast<std::int64_t>(first + (skipped * interval)); // <= now_: no overflow
  }
  for (auto at = next_tick_; at && is_due(*at, now_); at = next_tick_) {
    for (const auto &[id, price] : prices_) { // in InstrumentId order
      const auto spec = instrument_spec(id);
      if (!spec) {
        continue;
      }
      const std::int64_t tick = spec->tick_size.scaled();
      const auto step = static_cast<std::int64_t>(splitmix64(rng_) % 3U) - 1; // -1, 0 or +1 tick
      const std::int64_t next = price.scaled() + (step * tick);
      const auto moved = domain::Decimal::from_scaled(next > 0 ? next : price.scaled() + tick);
      queue(*at, Tick{.instrument = id, .last_price = moved, .provider_ns = *at});
      if (moved != price) { // working orders were checked at price already
        move_price(id, moved, *at);
      }
    }
    const std::int64_t after = deadline_after(*at, tick_interval_ns_);
    next_tick_ = after == *at ? std::nullopt : std::optional(after); // the end of time: stop
  }
  return now_;
}

void FakeBroker::move_price(const domain::InstrumentId &id, domain::Decimal price,
                            std::int64_t decided_ns) {
  prices_.insert_or_assign(id, price);
  const std::int64_t due = deadline_after(decided_ns, ack_latency_ns_);
  for (std::size_t order = 0; order < book_.size(); ++order) {
    if (book_[order].stage == Stage::working && book_[order].request.params.instrument == id) {
      cross(order, price, due);
    }
  }
}

void FakeBroker::set_price(const domain::InstrumentId &id, domain::Decimal price) noexcept {
  const Saving saving(this);
  move_price(id, price, observe(clock_->now_ns()));
}

} // namespace tp::adapters::fake
