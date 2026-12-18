# Controls

Status: **Engine-only**. The engine has Start, Stop algo and Square off, but `tpctl` cannot send
them yet. Square off's deadlines are not in the engine yet: it waits until every order it cancelled
or sent is final (an order whose cancel was refused is waited on, not cancelled again).

## Start and Stop algo

A deployment is one run of your strategy, named by an id such as `d1`. The engine accepts orders
from a strategy only while its deployment is `ACTIVE`, and only your Start makes it so. At most one
is `ACTIVE`.

| Request | What happens |
| --- | --- |
| Start `d2`, none `ACTIVE` | `d2` becomes `ACTIVE`; its strategy can connect and send orders |
| Start `d2` while `d1` is `ACTIVE` | Refused with `DEPLOYMENT_ACTIVE` |
| Any Start while Square off is running | Refused with `SQUARE_OFF_RUNNING`, even for the `ACTIVE` deployment |
| Start `d1` when `d1` is `STOPPED` | `d1` is `ACTIVE` again: the restart after a stop |
| Stop algo `d1` (or no id: the `ACTIVE` one) | `d1` becomes `STOPPED`, reason `OPERATOR_STOP` |
| Start an `ACTIVE`, or stop a `STOPPED`, deployment | Nothing changes; you get its current state |
| Stop algo `d9` (never started), or no id with none `ACTIVE` | Refused with `NOT_STARTED` |
| Start or Stop algo with a bad id, such as `my algo` | Refused with `INVALID_ARGUMENT` |
| Start `operator` (reserved for the operator's own orders) | Refused with `INVALID_ARGUMENT` |

Stop algo tells the strategy (`AlgoStopped`); its orders are then refused with `ALGO_STOPPED`, and
a strategy connecting for a deployment not `ACTIVE` gets `NOT_STARTED`.
It cancels and closes nothing: working orders and positions stay. Square off closes them.

A stop survives an engine restart until a Start. Orders the operator sends, such as Square off's,
are never refused by these rules.

## Square off

Square off first stops the algo: the `ACTIVE` deployment becomes `STOPPED` with reason
`SQUARE_OFF`, as with Stop algo, and its strategy's orders are refused with `ALGO_STOPPED`. It
stays `STOPPED` after Square off ends, also after a restart, until you Start it again.

It then works only on the platform's own orders and positions, bucket by bucket (instrument and
product): see the report below. A bucket where you only traded by hand never appears and is never
touched. In each bucket it cancels the platform's orders, also one sent there while it runs; in a
clear bucket it then sends one market close for the platform position left, never limited by the
per-order cap (the cap is yours, and Square off overrides it). An exchange limit, such as an F&O
freeze quantity, still applies: a close the broker rejects is `FAILED` (`CLOSE_REJECTED`). In an
ambiguous bucket it cancels the platform's own orders but sends no close: the bucket is
`SKIPPED_AMBIGUOUS`, "N platform orders cancelled".

A Square off request while one is running starts nothing: you get the running one, and nothing is
stopped, cancelled or sent again. A Start meanwhile is refused with `SQUARE_OFF_RUNNING`.

| Before Square off | What happens | Report |
| --- | --- | --- |
| Long 100 INFY, a manual position in TCS | Close sell 100 INFY; nothing for TCS | INFY `CLOSED`, `COMPLETE`, engine flat |
| Long 100, target sell 20 open; 1 of it fills as it is cancelled | Close sell 99 | `CLOSED`, "1 platform orders cancelled" |
| Long 200, cap 100 | Close sell 200, though a strategy close of 200 gets `CAP_QUANTITY` | `CLOSED` |
| Short 100 INFY | Close buy 100 | `CLOSED`, `COMPLETE`, engine flat |
| Long 50 NIFTY futures, lot 75 (not a whole lot) | No close: the engine refuses it | `FAILED` (`CLOSE_REFUSED`), "platform net 50", `INCOMPLETE` |
| No position, a buy resting | Buy cancelled | `NOTHING_TO_DO`, "1 platform orders cancelled", `COMPLETE` |
| Long 100, sold 40 by hand (ambiguous), target sell 20 open | Target cancelled, no close | `SKIPPED_AMBIGUOUS`, "1 platform orders cancelled", `INCOMPLETE` |
| Square off again while the first waits for a cancel | The same Square off; no second cancel | Still running |
| A buy resting; the broker refuses its cancel | Not cancelled again; waits for it | Still running |
| A buy resting; an operator buy sent in that bucket while Square off runs | Both cancelled | `NOTHING_TO_DO`, "2 platform orders cancelled", `COMPLETE` |

## Square off report

Square off looks only at buckets (instrument and product) where the platform has a position, orders
that are not final, or an order with fills missing. Buckets with only manual trades
never appear. In each bucket it cancels the platform's orders, waits for them to be final, then
sends one market close for the platform position left. An order still `pending_submit` cannot be
cancelled yet: Square off waits for it and cancels it once it is `working`. An order with a modify
still pending is waited on the same way; a modify whose outcome is `unknown` does not hold up the
cancel. A cancel is never sent twice in one Square off. An order that appears after the close was
sent is cancelled too. The cancels share one deadline and the close has its own, so Square off
always ends. The close does not wait for a market price. The report gives one state per bucket:

| State | Meaning |
| --- | --- |
| `CLOSED` | The close filled some and is final, the platform position is now 0, no platform order is left open and none is missing fills. |
| `NOTHING_TO_DO` | The platform position was 0 and no close was needed, or the close was rejected, expired or cancelled with no fill received by the close deadline and the platform position is 0 (another order filled meanwhile); orders, if any, are final and none is missing fills. |
| `SKIPPED_AMBIGUOUS` | The bucket is ambiguous: the platform's own orders were cancelled and no close was sent. Shown as "N platform orders cancelled", plus any orders not final in time and any `unknown` orders. |
| `INCOMPLETE_UNKNOWN` | The detail says why: `UNKNOWN_ORDER` (a platform order or the close is `unknown`; it cannot be cancelled and, in this release, stays `unknown`), `CANCEL_UNCONFIRMED` (an order sent a cancel was not final by the deadline), `CANCEL_NOT_SENT` (an order stayed `pending_submit`, or its modify stayed pending, until the deadline), `CLOSE_NOT_FINAL` (the close was not final by its deadline), `CLOSE_FILLS_MISSING` (at the close deadline the close was reported filled but not all its fills were received, or the broker reported more of it filled than the fills received; at any position), or `ORDER_FILLS_MISSING` (at the cancel or close deadline another platform order was reported filled but not all its fills were received, or it is final, for example cancelled, and the broker reported more of it filled than the fills received; at any position). The highest filled amount the broker has reported for an order counts; a report below the fills received is ignored. When several apply, the first in this order: `CLOSE_NOT_FINAL`, `CLOSE_FILLS_MISSING`, then `ORDER_FILLS_MISSING`, `UNKNOWN_ORDER`, `CANCEL_UNCONFIRMED`, `CANCEL_NOT_SENT`. |
| `INCOMPLETE_RESIDUAL` | Decided at the close deadline: the close filled some and is final, with no fills missing, but the platform position is not 0: an over-close after a late fill, or a partial close (part filled, then rejected, expired or cancelled). The residual is shown and never corrected automatically. Shown as "platform net N". |
| `FAILED` | The close was refused, or rejected, expired or cancelled with no fill received by the close deadline. The position shown ("platform net N") is the current one; another order may have changed it. The reason says why: `CLOSE_REFUSED` (the engine refused to send the close; its reject code is shown), `CLOSE_REJECTED` (the broker rejected the close), `CLOSE_EXPIRED` (the close expired) or `CLOSE_CANCELLED` (the broker or exchange cancelled the close; the platform never cancels its own close). |

After the close is sent, any other platform order still open is waited on until the close deadline:
the bucket is never `CLOSED` while an order is open. Fills can arrive after an order's final
status, so the close is waited on the same way unless it is filled with all its fills received and
the platform position is 0: that is `CLOSED` at once, including when a late fill completes it. At
the close deadline, a close with fills missing is `INCOMPLETE_UNKNOWN` (`CLOSE_FILLS_MISSING`) and
counted as unknown, so the report is not engine flat. Otherwise position 0 is `CLOSED` if the close
filled some, else (rejected, expired or cancelled with no fill) `NOTHING_TO_DO`. A bucket that
becomes ambiguous after the close is `SKIPPED_AMBIGUOUS`, never `CLOSED`.

A platform order reported filled before all its fills are received (more filled than ordered is
not missing), or final with more of it reported filled by the broker than the fills received,
holds up the close: no close is sent until its fills arrive, within the cancel
deadline, and the close is then sized from the position they leave. If they are still missing at
the cancel deadline, no close is sent and the bucket is `INCOMPLETE_UNKNOWN`
(`ORDER_FILLS_MISSING`). After the close, such an order is waited on until the close deadline,
then is `ORDER_FILLS_MISSING`, never `CLOSED`. Either way it is counted as unknown, so the report
is not engine flat.

The close is sized when it is sent, so a fill that arrives while the cancels are pending is
included. The report is `COMPLETE` only if every bucket is `CLOSED` or `NOTHING_TO_DO`; otherwise
it is `INCOMPLETE`, and you can run Square off again.

Examples, all long positions closed with a sell unless marked:

| Platform position and orders | What happens | State |
| --- | --- | --- |
| Short 50, no orders | Buy 50 sent at once and fills | `CLOSED`; report `COMPLETE`, engine flat |
| Long 100, target sell 20 | Target cancelled, but 10 of it filled first | Close sell 90 sent |
| Long 20, entry sell 50 | All 50 fill before the cancel lands; short 30 | Close buy 30 sent |
| Long 20, target sell 20 | All 20 fill before the cancel lands | `NOTHING_TO_DO` |
| Long 100, target sell 20 `pending_submit` | Waited on until it is `working` | Cancel sent |
| Long 100, sell 20 `unknown`, sell 30 working | Sell 30 cancelled, no close | `INCOMPLETE_UNKNOWN` (`UNKNOWN_ORDER`), 1 cancelled, 1 unknown |
| Long 100, target sell 20 | Reported filled before its fills; they arrive (long 80) | Close sell 80 sent |
| Long 100, target sell 20 | Reported filled; none of its fills arrive by the cancel deadline | No close; `INCOMPLETE_UNKNOWN` (`ORDER_FILLS_MISSING`), long 100, 1 unknown |
| Long 100, target sell 20 | Cancelled; the broker reports 20 filled, but none of its fills arrive by the cancel deadline | No close; `INCOMPLETE_UNKNOWN` (`ORDER_FILLS_MISSING`), long 100, 1 unknown |
| Long 100, sell 20 with its cancel unanswered | No close after the deadline | `INCOMPLETE_UNKNOWN` (`CANCEL_UNCONFIRMED`) |
| Long 100, sell 20 still `pending_submit` at the deadline | No cancel sent, no close | `INCOMPLETE_UNKNOWN` (`CANCEL_NOT_SENT`) |
| Long 100, close sell 100 sent | Still working at its deadline | `INCOMPLETE_UNKNOWN` (`CLOSE_NOT_FINAL`) |
| Long 100, target sell 20 cancelled, close sell 100 sent, then a late fill of 20 on the target | Close fills; still short 20 at the close deadline | `INCOMPLETE_RESIDUAL`, residual short 20, 1 cancelled |
| Long 100, close sell 100 sent | Rejected, nothing filled by the close deadline | `FAILED` (`CLOSE_REJECTED`), long 100 |
| Long 100, close sell 100 sent | Expired, nothing filled by the close deadline | `FAILED` (`CLOSE_EXPIRED`), long 100 |
| Long 100, close sell 100 sent | Cancelled by the exchange, nothing filled by the close deadline | `FAILED` (`CLOSE_CANCELLED`), long 100 |
| Long 100, close sell 100 sent | Expired, then fills of 60 arrive before the close deadline | `INCOMPLETE_RESIDUAL`, residual long 40 |
| Long 100, close sell 100 sent | 60 fill, then the rest is rejected | `INCOMPLETE_RESIDUAL`, residual long 40 |
| Long 100, close sell 100 sent, then a sell 40 added | Close fills 60, then is rejected; the sell 40 fills before it could be cancelled | `CLOSED` at the close deadline |
| Long 20, target sell 20 cancelled, close sell 20 sent, then a late fill of 20 on the target | Close rejected, nothing filled by the close deadline | `NOTHING_TO_DO`, 1 cancelled |
| Long 100, close sell 100 sent, then another sell 100 fills | Close reported filled before its fills; they arrive and leave short 100 at the close deadline | `INCOMPLETE_RESIDUAL`, residual short 100 |
| Long 100, close sell 100 sent | Close reported filled before its fills; the fills arrive | `CLOSED` once they do |
| Long 100, close sell 100 sent | Close reported filled; only 60 of its fills arrive by the close deadline | `INCOMPLETE_UNKNOWN` (`CLOSE_FILLS_MISSING`), long 40, 1 unknown |
| Long 100, close sell 100 sent, then another sell 100 fills | Close reported filled; none of its fills arrive by the close deadline | `INCOMPLETE_UNKNOWN` (`CLOSE_FILLS_MISSING`), position 0, 1 unknown |
| Long 100, close sell 100 sent | Expired; the broker reports 100 filled but no fill arrives by the close deadline | `INCOMPLETE_UNKNOWN` (`CLOSE_FILLS_MISSING`), long 100, 1 unknown |
| Long 20, target sell 20 cancelled, close sell 20 sent, then a late fill of 20 on the target | Close rejected; the broker reports 20 filled but no fill arrives by the close deadline | `INCOMPLETE_UNKNOWN` (`CLOSE_FILLS_MISSING`), position 0, 1 cancelled, 1 unknown |
| Long 100, close sell 100 sent | Close fills; the broker's report says only 60 filled | `CLOSED` at once (the lower report is ignored) |
| Long 100, close sell 100 rejected, then a sell 20 added | Sell 20 cancelled, even after the close deadline | Cancel sent |
| Long 100, close sell 100 sent, then a sell 20 added | Close fills; sell 20 cancelled | `CLOSED`, 1 cancelled |
| Long 100, close sell 100 sent, then a sell 20 added | Close fills; sell 20 sent a cancel but still working at the close deadline | `INCOMPLETE_UNKNOWN` (`CANCEL_UNCONFIRMED`), 1 not final |
| Long 100, close sell 100 sent, then a sell 20 added | Close fills; the sell 20 is reported filled but none of its fills arrive by the close deadline | `INCOMPLETE_UNKNOWN` (`ORDER_FILLS_MISSING`), position 0, 1 unknown |
| Long 100, close sell 100 sent | Close fills, then the bucket becomes ambiguous | `SKIPPED_AMBIGUOUS` |

### When Square off cannot finish

Each phase of a bucket has a deadline, the 10 second dispatch deadline, so Square off always ends.
The cancels share one, from the first cancel or wait; the close has its own, from when it is sent.
Nothing is retried or corrected automatically:

- A cancel not confirmed by the deadline is never sent again: the order keeps its pending cancel,
  marked unconfirmed, and the bucket is `INCOMPLETE_UNKNOWN` (`CANCEL_UNCONFIRMED`).
- An `unknown` platform order cannot be cancelled and, in this release, stays `unknown`: no close
  is sent and the bucket is `INCOMPLETE_UNKNOWN` (`UNKNOWN_ORDER`). A close the broker has not
  answered by its deadline becomes `unknown` the same way and is never sent again.
- The close never waits for a market price, also right after a restart, so there is no "no
  reference price" outcome.
- A fill that arrives after the close was sent and over-closes is reported as a residual,
  `INCOMPLETE_RESIDUAL`, never corrected.

The operation then ends `INCOMPLETE` and Start is allowed again. Square off again is a new
operation, with a new close key for each bucket (`sq:<operation>:<bucket>`).

A Square off still running when the engine restarts resumes on its own. A bucket already done keeps
its result. The others go on from what was recorded, with a fresh deadline from the restart: the
close is found by its key and never sent again, and a cancel is never sent again. Fills the
broker's replay shows missing are still waited on.

| Before Square off | What happens | Report |
| --- | --- | --- |
| Long 100, target sell 20 whose cancel is never answered | No second cancel, no close | At the deadline `INCOMPLETE_UNKNOWN` (`CANCEL_UNCONFIRMED`), "0 platform orders cancelled, 1 not final", `INCOMPLETE` |
| Long 100, target sell 20 `unknown` | No cancel, no close | `INCOMPLETE_UNKNOWN` (`UNKNOWN_ORDER`), "1 unknown", at once |
| Long 100; the broker answers nothing | Close sell 100 sent once, `unknown` at its deadline | `INCOMPLETE_UNKNOWN` (`UNKNOWN_ORDER`), "1 unknown" |
| Long 100, just restarted, no price yet | Close sell 100 sent at once | `CLOSED`, `COMPLETE` |
| Long 100, target sell 20 cancelled, close sell 100 sent, then a late fill of 20 on the target | No second close | At the close deadline `INCOMPLETE_RESIDUAL`, "1 platform orders cancelled, platform net -20" |
| The first row, then the cancel is confirmed; Square off again | Operation 2, close sell 100 with key `sq:2:1` | `CLOSED`, `COMPLETE` |
| Long 100, close sell 100 sent; restart before the broker answers | Resumed; the bucket waits, `unknown` close and all, then takes the close's late answer; nothing sent again | `CLOSED`, `COMPLETE` |
| Long 100; the engine stops after recording the close, before sending it | After the restart the close (key `sq:1:1`) is `unknown`, never sent; nothing answers it | At the deadline from the restart `INCOMPLETE_UNKNOWN` (`UNKNOWN_ORDER`), "1 unknown" |
| Long 100, target sell 20 reported `cancelled` with 20 filled, no fill arrived; restart, the broker replays that report | No close | At the deadline `INCOMPLETE_UNKNOWN` (`ORDER_FILLS_MISSING`), "1 unknown" |
| Long 100, target sell 20; the engine stops after recording its cancel, before sending it | After the restart the cancel is never sent | At the deadline from the restart `INCOMPLETE_UNKNOWN` (`CANCEL_UNCONFIRMED`), "0 platform orders cancelled, 1 not final" |
| NIFTY closed, INFY waiting for a cancel answer; restart, the broker replays the answer | NIFTY kept as it was; INFY closes with key `sq:1:2` | Both `CLOSED`, `COMPLETE` |

### Engine flat is not account flat

The report says `engine_flat` when every bucket ended with platform position 0, no platform orders
left that are not final, and no order (the close included) with fills missing. It never says the
account is flat, because manual trades are not counted. An ambiguous bucket at platform position 0
with nothing open or unknown is engine flat but still makes the report `INCOMPLETE`.

Example: the platform bought 100 and you sold 40 by hand in Kite, so the account holds 60 and the
bucket is ambiguous. The platform also has a target sell 20 open. Square off cancels the target
and sends no close: closing the platform's 100 would leave the account short 40. The bucket is
`SKIPPED_AMBIGUOUS`, "1 platform orders cancelled", and the report is `INCOMPLETE` and not engine
flat. Close the remaining 60 yourself in Kite if you want the account flat.
