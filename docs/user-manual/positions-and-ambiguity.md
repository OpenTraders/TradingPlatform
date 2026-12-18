# Positions and ambiguity

Status: **Engine-only**. These are the engine's rules for fills and exits. No order path uses them
yet, and the SDK and `tpctl` cannot show positions yet.

## Platform position and fills

The platform position in an instrument and product is the sum of the fills of the platform's own
orders there: buy fills add, sell fills subtract. Trades made outside the platform, for example by
hand in Kite, are never part of it. The engine counts each order's fills into its position, overfills
included (see [Ambiguous buckets](#ambiguous-buckets)).

An order's filled quantity comes only from its fills, never from a broker status report (see
[Order statuses](orders.md#order-statuses)). Each fill has an id from the broker, and a fill
delivered again, for example after a reconnect, is counted once. A repeat with another quantity or
side is reported as an error (a conflict) and not counted. So is a fill without an id, with a
quantity of zero or less, on the other side from its order, or that would overflow the filled total.
The engine also refuses a fill in another instrument or product than its order's, or naming a broker
order id that another order has. Such an invalid fill is recorded without its order, except one
without an id or quantity, which is only reported; a conflict is not recorded. A recorded invalid
fill makes its bucket ambiguous (`EXTERNAL_FILL`), as the platform position leaves it out; a
conflict does not, and is reported once, not on any redelivery or replay. A conflicting repeat that
raises the quantity leaves the bucket unmarked until a later release checks it against the broker's
reported position (now only noted in the audit log). A fill in another account than the platform's
is only noted in the audit log.

For order `F1`, a `buy 100` filled by fill `F1-1` of 100, these fills arrive in turn:

| Fill | Result |
| --- | --- |
| `F1-9` sell 10 | Error, recorded without the order; bucket ambiguous (`EXTERNAL_FILL`) |
| `F1-8` buy 10 in product `delivery` | Error, recorded without the order; `delivery` bucket ambiguous |
| `F1-1` buy 50 | Error (a conflict), not recorded |
| `F1-9` sell 10 again | Nothing new |
| A fill without an id, buy 10 | Error, not recorded |
| `F1-7` buy 0 | Error, not recorded |

The order stays `filled`, filled 100, and the position stays 100.

A fill can arrive before the broker has confirmed the order. It counts, gives the order the broker
order id it names, and moves the order to
`partially_filled`, or to `filled` (clearing `cancel_pending` and `cancel_unconfirmed`) once the
whole quantity has filled. A fill after a final status, such as `cancelled`, is real: it is counted
and the order keeps its status. An overfill, more filled than ordered, is never dropped: the whole
fill counts and the order becomes `filled` unless it already has a final status. The bucket
(instrument and product) becomes ambiguous with reason `OVERFILL`.

For a `buy 100` order, with fill ids `F1` to `F4` (buy fills unless marked):

| Order is | Fills that arrive | Result |
| --- | --- | --- |
| `working` | `F1` 40, then `F2` 60 | `partially_filled`, filled 40, then `filled`, filled 100 |
| `working` | `F1` 40, then `F1` 40 again (counted once), or `F1` 60 or `F1` sell 40 (a conflict) | `partially_filled`, filled 40 |
| `working` | `F4` sell 10 | `working`, filled 0; error, not counted |
| `pending_submit` or `unknown` | `F1` 40, or `F1` 100 | `partially_filled`, filled 40, or `filled`, filled 100 |
| `partially_filled`, filled 40, cancel pending | `F2` 60 | `filled`, filled 100; cancel flags cleared |
| `cancelled`, filled 40 | `F2` 20 | `cancelled`, filled 60 |
| `rejected`, `expired` or `filled`, filled 0 | `F1` 20 | Same status, filled 20 |
| `partially_filled`, filled 60 | `F2` 50, then `F3` 5 | `filled`, filled 110, then 115; both overfills (`OVERFILL`) |

## Ambiguous buckets

A bucket (instrument and product) is ambiguous when the platform's position there may no longer
match the account's. The engine marks it, with the first reason only:

- `EXTERNAL_FILL`: a fill without the platform's order identity (no tag of ours and no broker order
  id of a platform order) arrives in the bucket, for example a manual trade in Kite. The fill is
  recorded without an order and is not part of the platform position. A recorded invalid fill
  counts as one; a fill without an id or quantity is not recorded and marks nothing (see above).
- `OVERFILL`: a platform order fills more than its quantity. The whole fill still counts.
- `POSITION_MISMATCH`: the broker's position for the bucket differs from the platform position. It
  is compared only on settled evidence: every platform order in the bucket is final with all its
  fills received, and the position report is newer than the bucket's last platform fill, so a report
  that predates a fill raises no alarm. Known limitation: while a platform order is open in the
  bucket (for example a resting stop-loss) the comparison does not run, so a manual trade made
  meanwhile is found once that order is final, or at once if the broker reports it as a fill. After
  a restart the broker position is unknown until the broker reports it again. An order of unknown
  outcome (`UNKNOWN`) counts as open, so its bucket is not compared until it is resolved. A fill the
  broker already counts in its position but has not yet delivered may give the reason
  `POSITION_MISMATCH` instead of `EXTERNAL_FILL` or `OVERFILL`. Positions of another account are
  ignored.

The mark is saved with the fill and survives a restart. The engine reports one event when a
bucket becomes ambiguous; a fill delivered again marks nothing, and a mark recovered at a restart
is not reported again (clients see it in the snapshot). A mark cannot be cleared yet.

Known limitation: Kite reports trades without the platform's tag. A fill that arrives before the
broker has confirmed the order, so before the platform knows its broker order id, is taken as
external and marks the bucket `EXTERNAL_FILL`. It counts once the order is matched, but the bucket
stays ambiguous although nothing was traded outside the platform. A later release fixes this.

| Platform position | What happens | Result |
| --- | --- | --- |
| none in `NSE:TCS` | Manual buy 7 in `NSE:TCS` | `NSE:TCS` ambiguous (`EXTERNAL_FILL`), platform position 0 |
| `buy 100` resting in `NSE:INFY` | Manual sell 3 in `NSE:INFY` | `NSE:INFY` ambiguous (`EXTERNAL_FILL`), order unchanged |
| long 100 | Manual sell 40 | Ambiguous (`EXTERNAL_FILL`), platform position 100; `sell` without quantity rejected `AMBIGUOUS_BUCKET` |
| `buy 100` | Fills of 100, then 5 | Ambiguous (`OVERFILL`), platform position 105; a further overfill of 5 makes it 110, still one mark |
| `buy 100` working | Fill `F1-1` buy 40 without our identity, then again with our tag | Ambiguous (`EXTERNAL_FILL`), then the order has filled 40 and the bucket stays ambiguous |
| none in `NSE:INFY` | Broker reports 50 (held before the platform) | Ambiguous (`POSITION_MISMATCH`) |
| `buy 100` filled | Broker reports 100 | Not ambiguous |
| `buy 100` resting | Broker reports 50, then the order is cancelled | Ambiguous (`POSITION_MISMATCH`) only once the order is cancelled |
| `buy 100` filled | A broker report of 0 taken before that fill arrives after it | Not ambiguous; a newer report of 70 marks it `POSITION_MISMATCH` |

## Exits in an ambiguous bucket

In an ambiguous bucket, a `close`,
`stoploss` or `target` without a quantity is rejected `AMBIGUOUS_BUCKET`. One with a quantity is
accepted only if the account can never flip: the broker's position must be on the same side as the
platform's, and the quantity plus the resting exits must fit within both positions. Resting exits
are the remaining quantity of the platform's working orders on the exit side in that bucket; an
order still `pending_submit` or `unknown` counts in full. An exit is checked only against a
broker position reported after the bucket's last recorded fill, ours or not. The checks run in this
order, and only the first failure is reported:

1. The normal purpose check (see [Purpose tags](orders.md#purpose-tags)).
2. No such broker position yet: `BROKER_POSITION_UNKNOWN`.
3. Broker position flat, on the other side, or smaller than quantity plus resting exits:
   `AMBIGUOUS_EXCEEDS_BROKER_POSITION`.
4. Quantity plus resting exits larger than the platform's position: `PURPOSE_WOULD_FLIP`.

With a platform position of long 100 (`close`, `stoploss` and `target` alike):

| Broker position | Resting exits | Exit | Result |
| --- | --- | --- | --- |
| long 60 (manual `sell 40`) | none | `sell 60` | Accepted |
| long 60 | none | `sell 61` or `sell 100` | Rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION` |
| long 60 | none | `sell` without quantity | Rejected `AMBIGUOUS_BUCKET` |
| long 150 (manual long 50 held before) | none | `sell 100` | Accepted |
| long 150 | none | `sell` without quantity | Rejected `AMBIGUOUS_BUCKET` |
| long 60 | `sell 40` | `sell 20` | Accepted |
| long 60 | `sell 40` | `sell 21` | Rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION` |
| long 40 | `sell 40`, 20 of it filled | `sell 20` | Accepted |
| long 40 | `sell 40`, 20 of it filled | `sell 21` | Rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION` |
| long 150 | `sell 100` | `sell 10` | Rejected `PURPOSE_WOULD_FLIP` |
| flat, or short 60 | none | `sell 10` | Rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION` |
| not reported yet | `sell 20` (sent before a restart) | `sell 60` | Rejected `BROKER_POSITION_UNKNOWN` |

Resting exits count, so with the platform long 100 and the broker long 60, a first `sell 60` is
accepted. While it rests, a second `sell 60` is rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION`. After
the first is cancelled, a new `sell 60` is accepted. A short position mirrors this: with the
platform short 100 and the broker short 60, `buy 60` is accepted and `buy 61` is rejected.

An exit the broker has not answered yet (`pending_submit`), or whose outcome is `unknown`, counts in
full: while a `sell 60` waits for its answer, even `sell 1` is rejected
`AMBIGUOUS_EXCEEDS_BROKER_POSITION`. After a restart the broker position is unknown until the broker
reports it again, and an exit that would otherwise be accepted is rejected
`BROKER_POSITION_UNKNOWN`. Orders sent before the restart still count: with the platform long 100
and a `sell 20` sent just before it, once the broker reports long 60 again `sell 41` is rejected
`AMBIGUOUS_EXCEEDS_BROKER_POSITION` and `sell 40` is accepted.

A bucket that is not ambiguous reserves nothing for resting exits: with the platform long 100, a
`stoploss` `sell 100` and a `target` `sell 100` can rest together.

Plain `order` is limited only by the per-order cap, in an ambiguous bucket too, but counts as a
resting exit: after an `order` `sell 100`, `sell 1` is rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION`.
