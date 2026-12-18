# Reliability

Status: **Engine-only**. The engine applies these rules to the broker's reports today; the SDK and
`tpctl` cannot show them yet.

## How an UNKNOWN order gets resolved

An order is `unknown` when the engine cannot tell whether the broker got it (see
[Request keys and unknown outcomes](orders.md#request-keys-and-unknown-outcomes)). The engine never
guesses: it never marks such an order failed and never sends it again. Only evidence from the
broker resolves it, a status report or a fill that names the order. A report names the order by
the tag the engine sent with it, or else by the broker's order id.

Every report the broker sends about the order counts, not only its answer to the submit. So when
the broker's answer is lost, the order is resolved by the next report about it:

| What happens | Order |
| --- | --- |
| The order is sent; the broker's answer is lost | `pending_submit` |
| The dispatch deadline passes | `unknown`; you get it as the answer |
| Its fill `F1-1` of 100 arrives with the order's tag | `filled`, filled 100 |
| The broker's `filled` report names the order `F1` | `filled`, broker order id `F1`; it was sent once |

A fill can also arrive before the broker's answer to the submit. It counts at once: a `buy 100`
whose whole fill arrives first is answered `filled`, filled 100, and the broker's late answer then
only adds the broker order id.

A report from a broker that does not echo the tag is matched by the broker order id the engine
already has: an order `working` as `F1` becomes `filled` on a fill of 100 for `F1`.

A report or answer whose broker order id already belongs to another order changes nothing: it is
recorded as a conflict (`order_update_conflict`) once, not again when the broker sends or replays
the same report, and a submit still waiting on it becomes `unknown` at its dispatch deadline.

Reports and fills can arrive late, twice or out of order, and after a restart the broker replays
them. A fill is counted once, by its fill id: a fill `F1-1` of 100 delivered twice, or replayed
after a restart, leaves the order filled 100 and the position 100. No report moves an order
backwards:

| Order is | Broker reports | Result |
| --- | --- | --- |
| `filled` | `working`, sent again after the `filled` report | Ignored: stays `filled`, nothing reported |
| `filled` | Its reports replayed after a restart | Ignored: stays `filled`, nothing reported |
| `rejected` without a broker order id | `rejected` naming `F1` | Stays `rejected`; the broker order id `F1` is recorded |

## If the engine crashes or restarts

An order the engine recorded is still there after a restart: one that comes back `unknown` stays so
or becomes `working` once the broker reports it, and one that was `filled` stays `filled`. If the
engine stops while it handles your submit, you get no answer. After the restart, send the same
order again with the same request key: you get the order if it was recorded, and a new order only
if it was not. An order that was in flight when the engine stopped comes back `unknown` and is
never sent again automatically, as the engine cannot tell whether the broker got it. A fill the
engine was handling when it stopped is counted once: the `buy 100` at `1500` is `filled` 100 with
one fill and a position of 100 after the restart, whether or not the fill was recorded before.

Where the engine stopped decides what you get for a `buy 100` sent again with the same key `k1`:

| The engine stopped | After the restart | You get for `k1` | Sent to the broker |
| --- | --- | --- | --- |
| Before the order was recorded | Nothing recorded | A new order, `working` once the broker answers | Once, by the new submit |
| After it was recorded, before it was sent | `unknown`, and it stays so | The order, `unknown`, even much later | Never |
| After it was sent, with the broker's `working` answer not yet recorded | `unknown`; the broker's replayed report makes it `working`, broker order id `F1` | The order, `unknown`, then `working` | Once |

After a restart, check your strategy's orders that are `unknown`: send each again with its key, and
compare them with the broker's order book (in Kite). An `unknown` order the broker shows is resolved
as soon as the broker reports it. Do not place a replacement with a new key until you know the
first one is not at the broker: the engine would send both.

**Limitation in this release:** an order recorded but never sent (the second row) has no way out of
`unknown`. The broker has never seen it, so no report will ever resolve it. You can:

- check the broker's order book to confirm it is not there;
- send it again with the same key, which returns it, `unknown`, without sending it;
- place exits with an explicit quantity. In an ambiguous bucket its remaining quantity counts as a
  resting exit (see [Exits in an ambiguous bucket](positions-and-ambiguity.md#exits-in-an-ambiguous-bucket)).

You cannot cancel it or have the engine mark it failed. Square off cannot finish its bucket: it
reports `INCOMPLETE_UNKNOWN` (`UNKNOWN_ORDER`), or `SKIPPED_AMBIGUOUS` with the order counted as
unknown in an ambiguous bucket (see [Square off report](controls.md#square-off-report)).

## What is kept across restarts

The engine records each change before it acts on it, and a restart rebuilds the engine from that
record. The engine then asks the broker to replay its orders, fills and positions.

| Kept | After a restart |
| --- | --- |
| Orders | Each order with its status, broker order id and fills. One in flight comes back `unknown` (see above); one whose cancel was in flight comes back `cancel_unconfirmed` (see [Cancelling an order](orders.md#cancelling-an-order)) |
| Fills | Each recorded fill, counted once. A fill the engine was handling but had not recorded is replayed by the broker and counted then, once |
| Platform positions | Recomputed from the recorded fills, overfills included |
| Ambiguous buckets | Still ambiguous, with their first reason; not reported again |
| Stopped algos | Still `STOPPED` until a Start (see [Start and Stop algo](controls.md#start-and-stop-algo)) |
| A running Square off | Resumed: buckets already done keep their result, the others go on with a fresh deadline, and a close already sent is never sent again (see [When Square off cannot finish](controls.md#when-square-off-cannot-finish)) |

The broker position is not kept: after a restart the engine reads it from the broker again.
Until the broker reports it, or when the broker could not report positions, the broker position is
unknown: an exit with a quantity in an ambiguous bucket is rejected `BROKER_POSITION_UNKNOWN` until
the broker reports the position again (see
[Exits in an ambiguous bucket](positions-and-ambiguity.md#exits-in-an-ambiguous-bucket)). Reading
it again does not by itself mark a bucket ambiguous: one whose position matches the broker's stays
as it was.

| Before the restart | After the restart |
| --- | --- |
| A `buy 100` filled 100 and then 5 more; a `buy 100` resting at `1400`; a manual buy 7 in `NSE:TCS`; algo `d1` stopped | The first `filled` 105, the second `working`; positions 105 in `NSE:INFY` and 0 in `NSE:TCS`; `NSE:INFY` ambiguous (`OVERFILL`), `NSE:TCS` ambiguous (`EXTERNAL_FILL`); strategy orders rejected `ALGO_STOPPED`, a close `sell` without quantity `AMBIGUOUS_BUCKET` |
| Long 100, then a manual sell 40 in Kite (broker position 60); long 1 in `NSE:TCS` | Still ambiguous (`EXTERNAL_FILL`), platform position 100; `NSE:TCS` not ambiguous, broker position 1. Before the replay a `sell 60` close is rejected `BROKER_POSITION_UNKNOWN`; after it, `sell 61` is rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION` and `sell 60` accepted |
| Long 100, then a manual sell 40 in Kite, and the replay has no positions | `sell 60` rejected `BROKER_POSITION_UNKNOWN` until the broker reports 60 again, then accepted |
| A `buy 100` sent, the broker's `working` answer still on its way | `unknown`, then `working` (`F1`) when the answer arrives; sent once |
| A `buy 100` at `1500` whose fill `F1-1` of 100 was not yet recorded, then a second restart before the replay | `filled` 100, one fill, platform and broker position 100, not ambiguous |
