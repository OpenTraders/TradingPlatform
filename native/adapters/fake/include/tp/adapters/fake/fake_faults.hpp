#pragma once

#include <cstdint>

namespace tp::adapters::fake {

// Faults a test sets on a FakeBroker: order-side (IMPL-212) and account-side (IMPL-245, with
// FakeBroker::external_fill and set_account_position). Each flag is one-shot, cleared by what it
// applies to. A lost event is one the broker acted on but poll never returns: the fake
// still applies the outcome and records the event in its book as returned, so resync replays it
// (the C3 / lost-ack path). Fills are never lost, so the account counts them as delivered.
struct FaultPlan {
  // The next submit's answer (SubmitAccepted or SubmitRejected) and its first OrderUpdate are lost;
  // the order lives on and its later fills and updates are delivered.
  bool lose_next_ack = false;
  // The next submit is rejected definitively (reason "injected reject"): SubmitRejected, REJECTED.
  bool reject_next = false;
  // The next cancel's CancelResult and its CANCELLED OrderUpdate are lost; the cancel applies.
  bool lose_next_cancel_ack = false;
  // The next modify's ModifyResult and its OrderUpdate are lost; the modify applies.
  bool lose_next_modify_ack = false;
  // Each of the next n events poll returns (any kind) comes twice in a row; it is recorded once.
  std::uint64_t duplicate_next_events = 0;
  // While > 0 (not one-shot), each request received is answered this much later: its result, its
  // updates and the fills decided at receive. Chunk spacing is unchanged. Per order, each answer is
  // due no earlier than the order's previous one and every fill (also one a later set_price or tick
  // decides) no earlier than its latest answer, so a delay reorders events only across orders.
  std::int64_t delay_ns = 0;
  // The next accepted submit's first fill, if decided at receive (MARKET, or a LIMIT crossed
  // then), comes right before its SubmitAccepted and WORKING update instead of after them.
  bool deliver_fill_before_ack = false;
  // Once, right after the next terminal OrderUpdate poll returns for an order with an update
  // returned before it: that earlier update again (not recorded as returned; it may be one a
  // FaultPlan lost, so never delivered before).
  bool stale_update_after_terminal = false;

  // Account side. None changes how an AccountPosition's provider_ns is set (strictly increasing per
  // bucket; a resync position repeats it) or what resync replays, except resync_without_positions.
  //
  // The next fill poll returns (ours or external, not a replay) comes right after its bucket's
  // AccountPosition instead of that position coming after every event of the due time. It is still
  // the bucket's position at the end of the due time, so it already counts that fill and every
  // other change of the bucket due then: no position is newer than a fill of its due time it does
  // not count (nor of a later one, while ack_latency_ns exceeds the bucket's changes per due time).
  bool deliver_position_before_fill = false;
  // The next cancel of an order of ours: if it is working with a price (LIMIT or SL), one lot of it
  // fills at that price, the fill and its update queued right before the CancelResult (due with
  // it). So the cancel keeps that fill: CANCELLED with filled one lot, or a 1-lot order is FILLED
  // and the cancel answered "order is not open". Resync replays them as for any fill.
  bool fill_during_cancel = false;
  // If > 0 (one-shot), the next order whose fill is decided in full (at receive, set_price, a tick
  // or a modify) fills this many units more: one more chunk, due with its last, after its FILLED
  // update, then FILLED again with the overfilled cumulative. Cleared once used, so a cancel or
  // modify answered before the last chunk withdraws it too.
  std::int64_t overfill_next = 0;
  // The next resync replays orders and fills but no AccountPosition (as if the broker's position
  // fetch failed). Positions after fills are unaffected.
  bool resync_without_positions = false;
};

} // namespace tp::adapters::fake
