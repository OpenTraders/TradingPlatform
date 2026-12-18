# Orders

Status: **Engine-only**. These are the platform's order field, price, quantity, request-key and
status rules. The engine applies them, but the SDK and `tpctl` cannot send orders yet.

## Order fields

An order names an instrument, a product (`intraday`, `delivery` or `normal`), a side (`buy` or
`sell`), an order type and a purpose. Side is always required, even when quantity is omitted.

An instrument id is `EXCHANGE:SYMBOL` in capitals, written exactly: it is never corrected. A valid
id must also be a known instrument, otherwise the order is rejected.

| Id | Valid id? |
| --- | --- |
| `NSE:INFY`, `NFO:NIFTY26NOVFUT`, `NSE:M&M` or `NSE:BAJAJ-AUTO` | Yes |
| `nse:infy` or `NSE:infy` | No: lower case |
| `NSE`, `NSE:` or `:INFY` | No: exchange or symbol missing |
| `NSE:INFY:EQ` or `NSE:NIFTY 50` | No: character not allowed in the symbol |
| more than 64 characters | No: too long |

The order type decides which prices you give. Giving one that the type does not take is an error,
not ignored.

| Type | Price | Trigger |
| --- | --- | --- |
| `market` | Not allowed | Not allowed |
| `limit` | Required | Not allowed |
| `sl` | Required | Required |
| `sl_m` | Not allowed | Required |

Price and trigger must be above zero and a whole multiple of the instrument's tick size. Quantity
must be above zero and a whole multiple of its lot size. For a contract with tick `0.05` and lot
`75`:

| Field | Accepted | Rejected |
| --- | --- | --- |
| Price or trigger | `100.05`, `100.0500`, `0.05`, `99.5` | `100.03`, `99.97`, `0`, `-100` |
| Quantity | `75`, `150` | `100`, `0`, `-75` |

Quantity may be omitted only when the purpose is `close`, `stoploss` or `target`; that order exits
the whole position. Purpose `order` always needs a quantity.

The checks run in the order above: prices for the type, then price and trigger values, then
quantity. When several fail, only the first is reported.

## Prices and quantities

A price has at most four decimal places and is never rounded: anything that is not a plain decimal
number (optional `-`, digits, optional `.` and digits) is rejected. It is written in shortest form.

| You write | It means |
| --- | --- |
| `100.05` | `100.05` |
| `100.0500` | `100.05` |
| `0.0025` | `0.0025` |
| `-0` | `0` |
| `1.00005` | Rejected: more than four decimal places |
| `+1` or `1e3` | Rejected: not a plain decimal number |
| `922337203685477.5808` | Rejected: too large |

A quantity is a whole number of units (shares or contracts), never lots. For a contract with a lot
size of 75, one lot is quantity `75` and two lots are `150`; `1` and `100` are not whole lots.

A request key names one request. It is 1 to 64 characters, each a letter `A-Z` or `a-z`, a digit,
or one of `.` `_` `:` `-`. Keys are case-sensitive: `order-1` and `Order-1` are different keys.

| Key | Accepted? |
| --- | --- |
| `order-1` | Yes |
| `nifty.entry_2026-11-03:1` | Yes |
| 64 characters | Yes |
| empty, or 65 characters | No: wrong length |
| `order 1`, `order/1` or `order#1` | No: character not allowed |
| `ordreé` | No: letters outside `A-Z` and `a-z` are not allowed |

## Purpose tags

Every order carries one purpose: `order` opens or adds to a position; `close`, `stoploss` and
`target` exit one. The engine checks the purpose against the platform's own position in the same
instrument and product. That position comes only from the platform's filled orders, never from
the whole account.

`order` is limited only by the per-order cap: it may add to a position or reverse it.

`close`, `stoploss` and `target` may only reduce the platform's position, never increase it or turn
it to the other side:

| Platform position | Exit | Result |
| --- | --- | --- |
| long 100 | `sell 100` or `sell 40` | Accepted |
| long 100 | `buy 50` | Rejected `PURPOSE_WOULD_INCREASE`: same side as the position |
| long 100 | `sell 101` or `sell 200` | Rejected `PURPOSE_WOULD_FLIP`: larger than the position |
| none | `sell 100` or `buy 100` | Rejected `NO_PLATFORM_POSITION` |
| short 100 | `buy 100` or `buy 40` | Accepted |
| short 100 | `sell 50` | Rejected `PURPOSE_WOULD_INCREASE` |
| short 100 | `buy 101` | Rejected `PURPOSE_WOULD_FLIP` |

In a clear bucket, working orders do not count and do not reserve any of the position. With a long
100 and a stop-loss `sell 100` resting, a target `sell 100` is still accepted, so a full-size
stop-loss and a full-size target can rest together. If one fills, cancel the other yourself.

In an ambiguous bucket (the broker's position and the platform's position have disagreed, for
example after a manual trade), exits with a quantity must also fit within the broker's position,
and resting exits count: see
[Exits in an ambiguous bucket](positions-and-ambiguity.md#exits-in-an-ambiguous-bucket).

## Full-position exits

A `close`, `stoploss` or `target` without a quantity exits the platform's whole position in that
instrument and product. You still give the side, and it must be the side that reduces the
position.

| Platform position | Exit without quantity | Result |
| --- | --- | --- |
| long 100 | `sell` | Accepted as `sell 100` |
| short 75 | `buy` | Accepted as `buy 75` |
| long 100 | `buy` | Rejected `PURPOSE_WOULD_INCREASE` |
| none | `sell` | Rejected `NO_PLATFORM_POSITION` |
| ambiguous bucket, long 100 | `sell` | Rejected `AMBIGUOUS_BUCKET` |

The quantity is fixed when the order is placed and never resized. If the position later changes,
for example because another exit fills first, the resting order keeps its original quantity.

## Per-order cap

You set the cap yourself: a maximum quantity and a maximum value per order, given to the
`tp-engine` flags `--max-order-qty` and `--max-order-value` (not yet available); setting them when
you deploy comes later. It limits every order your strategy sends, including `close`, `stoploss`
and `target` and full-position exits; a full-position exit is capped at the quantity it resolves
to. An order exactly at a limit is accepted.

> **Square off ignores the cap.** Square off is your explicit instruction and is not limited by
> the cap: it closes the platform's whole position in that instrument and product, even when that
> position is larger than the cap. A position built from several orders can grow beyond the cap.
> Your strategy can then only exit it in pieces at or under the cap, while Square off closes it in
> full.

The value is the quantity times one reference price:

| Type | Reference price |
| --- | --- |
| `limit` or `sl` | The limit price |
| `sl_m` | The trigger |
| `market` | The last tick received for the instrument |

A `market` order sent before any tick has arrived is rejected `NO_REFERENCE_PRICE`. Square off closes
are exempt: they are uncapped and need no price.

With a maximum quantity of 100:

| Order | Maximum value | Result |
| --- | --- | --- |
| `limit` 100 at `100.05` | `10005` | Accepted: value `10005` |
| `limit` 100 at `100.05` | `10004.9999` | Rejected `CAP_VALUE` |
| `sl` 100, price `101`, trigger `99.5` | `10099.9999` | Rejected `CAP_VALUE`: valued at `101` |
| `sl_m` 100, trigger `99.5` | `9950` | Accepted |
| `market` 100, last tick `50.0001` | `5000` | Rejected `CAP_VALUE` |
| `market` 100, no tick yet | `1000000` | Rejected `NO_REFERENCE_PRICE` |
| `market` `close` without quantity, position long 101, last tick `100` | `1000000` | Rejected `CAP_QUANTITY` |

When several fail, only the first is reported: `CAP_QUANTITY`, then `NO_REFERENCE_PRICE`, then
`CAP_VALUE`. A value too large for the engine to compute is rejected `CAP_VALUE`.

## What happens when you submit

The engine handles every order in four steps, always in this order:

1. **Checks**, in this order: the request key's format; whether your strategy already used the
   key (see [Request keys and unknown outcomes](#request-keys-and-unknown-outcomes)); for your strategy's orders, its deployment must
   be `ACTIVE` (`NOT_STARTED`, or `ALGO_STOPPED` once stopped; operator orders such as a square-off still go); the fields
   (`INVALID_ARGUMENT`, also for an unknown instrument); the purpose; a full-position exit must
   come to whole lots; the per-order cap. Only the first failure is reported.
2. **Recorded**: the order is saved as `pending_submit`.
3. **Sent** to the broker.
4. **Answered**: the broker's answer is saved first, then you get the order: `working` if the
   broker accepted it, or `rejected` with the broker's reason, for example `injected reject` from
   the fake broker. With no answer in time, you get it `unknown`.

An order refused by a check is not recorded and never reaches the broker. An accepted order is
always recorded before it is sent, so after a crash the engine knows every order it may have sent. A
refused order does not use up its request key: you can send it again with the same key.

Not accepted and rejected by the broker are different:

| Outcome | You get | Recorded? | Request key |
| --- | --- | --- | --- |
| Refused by a check | An error, such as `CAP_QUANTITY` | No | Free: send it again |
| Rejected by the broker | The order, status `rejected`, with the broker's reason | Yes, final | Used: the same key returns this order again; a new order needs a new key |

A repeated broker answer changes nothing and you get the order only once.

A position that is not whole lots, for example after the exchange changed the lot size, cannot be
closed without a quantity.

| Platform position | Order | Cap | Result |
| --- | --- | --- | --- |
| none | `close` `buy 100` | 100 | Rejected `NO_PLATFORM_POSITION` |
| long 100 | `close` `sell 200` | 100 | Rejected `PURPOSE_WOULD_FLIP`, not `CAP_QUANTITY` |
| long 100 | `close` `sell` without quantity | 50 | Rejected `CAP_QUANTITY` |
| long 100 | `close` `sell` without quantity | 100 | Recorded as `sell 100`, then sent |
| long 50, lot size 75 | `close` `sell` without quantity | 100 | Rejected `INVALID_ARGUMENT`: `resolved quantity 50 is not a multiple of lot size 75` |
| long 50, lot size 75 | `close` `sell` without quantity | 40 | Rejected `INVALID_ARGUMENT`, not `CAP_QUANTITY` |

A `market` order is valued at the last tick the engine received. With a maximum value of `6999.9`,
a `market` `buy 2` of `NSE:TCS` sent before any tick is rejected `NO_REFERENCE_PRICE`; after a
tick at `3499.95` it is accepted (value `6999.9`, at the limit), and a `buy 3` is rejected
`CAP_VALUE`. A tick older than the last one kept, by the provider's time, does not change the price.

## Request keys and unknown outcomes

A request key names one action of your strategy, not one attempt to send it. The engine keeps every
key it recorded, also across restarts, and a key never makes a second order. Another strategy may
use the same key for its own order. When your strategy sends a key it already used:

| Sent again with the same key | You get |
| --- | --- |
| The same fields | The original order at once, with its status now: `pending_submit` before the broker answers, then `working`, `rejected` or `unknown`. Nothing is sent. |
| A changed field, for example price `1501` instead of `1500` | Rejected `KEY_CONFLICT`. Nothing is recorded or sent. |

The same fields means the same values: price `1500.00` is the same as `1500`. An omitted quantity
is a value of its own: a `close` `sell` without quantity, recorded as `sell 100`, is not the same
as `close` `sell 100`. The key is looked up before the other checks, so a retry gets its order even
when they would refuse it now, for example once its algo is stopped. With a cap of 100, quantity
`101` under a used key is rejected `KEY_CONFLICT`, not `CAP_QUANTITY`.

A key the broker rejected cannot be used again: sending it with the same fields returns the
`rejected` order, and with other fields `KEY_CONFLICT`. A new order needs a new key.

An order becomes `unknown` when the broker has not answered 10 seconds after it was sent, or when
the engine restarted before the answer. You get the `unknown` order as the answer. `unknown` means
the order may exist at the broker, and may even fill. The engine never sends it again. If the
broker's answer comes later, the order takes that status, for example `working`.

What to do with an `unknown` order:

- Send it again with the **same key**, or look it up by its key (not yet available), to see its
  status now. Never use a new key: that is a second order, which can double your position.
- Check the broker's order book. An `unknown` order may stay `unknown` if the broker never got it.

## Order statuses

Every order has one of eight statuses. A final status never changes again.

| Status | Meaning | Final? |
| --- | --- | --- |
| `pending_submit` | Recorded and sent or being sent; no answer from the broker yet | No |
| `working` | Accepted by the broker, nothing filled yet | No |
| `partially_filled` | Some of the quantity has filled | No |
| `filled` | The broker reports the order complete, or its fills reach the order quantity | Yes |
| `rejected` | The broker refused the order | Yes |
| `cancelled` | Cancelled at the broker | Yes |
| `expired` | Ended by the broker, for example at the end of the day | Yes |
| `unknown` | The engine cannot tell whether the order reached the broker (no answer in time, or the engine restarted while sending) | No |

`unknown` is never treated as failed, and the order is never sent again. Only a broker report or
fill for the order changes it, and any status the broker reports replaces it.

A status only moves forward: `pending_submit` and `unknown`, then `working`, then
`partially_filled`, then a final status. A broker report that is older than what the engine already
has is ignored. A report that contradicts the order (a different final status from the one the
order already has, or another broker order id) is not applied, and the order keeps the status it
has. If fills moved the order forward before the broker named it, an older report that only brings
the broker order id is still recorded; the status does not change.

| Order is | Broker reports | Result |
| --- | --- | --- |
| `filled` | `working` | Ignored: stays `filled` |
| `unknown` | `working` or `filled` | `working` or `filled` |
| `filled` | `cancelled` | Not applied: stays `filled` |

The filled quantity comes only from fills, never from a status report. If 40 of 100 have filled and
the broker reports `filled` before the remaining fills arrive, the status is `filled` and the
filled quantity stays 40 until those fills arrive.

Three flags are shown next to the status. They never change the status themselves.

| Flag | Meaning |
| --- | --- |
| `cancel_pending` | A cancel was recorded (and sent, unless the engine crashed first), and the order is not final yet |
| `cancel_unconfirmed` | The order was not final when the cancel's deadline passed, or when the engine restarted; the cancel is not sent again |
| `modify_pending` | A modify was sent and its outcome is not confirmed yet |

Reaching a final status clears `cancel_pending` and `cancel_unconfirmed`, but not `modify_pending`.

## Cancelling an order

You cancel an order by its engine order id; a cancel has no request key. Your strategy can cancel
only its own orders. The operator can cancel any platform order, also once the algo is stopped
(Square off does this). The engine checks, in order:

| Order | You get | Sent? |
| --- | --- | --- |
| Your algo is stopped | Rejected `ALGO_STOPPED` | No |
| Your algo is not started | Rejected `NOT_STARTED` | No |
| Not found, or another strategy's | Rejected `UNKNOWN_ORDER` | No |
| Final, for example `filled` or `cancelled` | The order, unchanged | No |
| Already `cancel_pending` | The order, unchanged | No: a cancel is sent only once |
| `pending_submit` or `unknown`, or no broker order id yet | Rejected `NOT_CANCELLABLE` | No |
| A modify of it is `pending` (once `unknown`, the cancel is sent) | Rejected `ACTION_PENDING` | No |
| `working` or `partially_filled` | The order with `cancel_pending` | Yes, once |

The cancel is saved before it is sent, so after a crash the engine knows it may have sent it. The
order stays `cancel_pending` until the broker's evidence ends it:

| The broker then | The order | Audit log |
| --- | --- | --- |
| Accepts the cancel | Unchanged, still `cancel_pending` | `cancel_accepted` |
| Cancels it | `cancelled`; both flags cleared | `cancel_confirmed` |
| Fills part of it (30 of 100), before or after it reports `cancelled` | `cancelled` with filled 30: the fill counts, and your position is 30 | `cancel_confirmed` |
| Fills it in full before the cancel lands, also after the deadline | `filled`; both flags cleared | `cancel_rejected` (`filled`) |
| Refuses the cancel before the order is final | Keeps its status; both flags cleared, and a later `cancelled` report still applies | `cancel_rejected` (the broker's reason) |

A broker answer after the cancel ended changes nothing.

**Cancel deadline.** If the order is not final 10 seconds after the cancel was sent (the dispatch
deadline), even if the broker accepted it, the order keeps `cancel_pending` and gets
`cancel_unconfirmed`; after a restart, at once. The cancel is never sent again, even when you cancel
again. Later evidence still ends it, for example a `cancelled` report replayed on reconnect.

What to do with a `cancel_unconfirmed` order:

- Check the broker's order book. The order may be cancelled, still working, or filling.
- Do not place a new order to replace it until it is final: the original may still fill.
- If the engine crashed right after saving the cancel, the cancel never reached the broker and the
  order stays `cancel_unconfirmed`. Nothing shows this apart from a lost answer, so always check the
  broker's book and cancel the order there yourself if it is still open.

## Modifying an order

A modify changes the quantity, price or trigger of one order, named by its engine order id; a value
you leave out stays as it is. The new quantity is the whole order, fills included. Each modify has
its own request key, separate from order keys: an order placed with key `k1` can be modified with
key `k1`. The same key with the same order and values returns that modify again, with its status
now (`pending`, `confirmed`, `rejected` or `unknown`) and the order as it is now, even once the
order is `filled` or your algo is stopped; nothing is sent. A changed value, for example quantity
`70` instead of `80`, is rejected `KEY_CONFLICT`. A new modify is then checked in this order:

| Order or new values | You get | Sent? |
| --- | --- | --- |
| No new value, or a malformed key | Rejected `INVALID_ARGUMENT` | No |
| Your algo is stopped, or not started | Rejected `ALGO_STOPPED` or `NOT_STARTED` | No |
| Not found, or another strategy's | Rejected `UNKNOWN_ORDER` | No |
| Final, `pending_submit` or `unknown`, or no broker order id yet | Rejected `NOT_MODIFIABLE` | No |
| `cancel_pending` (also once `cancel_unconfirmed`), or `modify_pending` (also once the modify is `unknown`) | Rejected `ACTION_PENDING` | No |
| A quantity below the filled one: with 40 filled, `30` (`40` is accepted: nothing more fills) | Rejected `INVALID_ARGUMENT` | No |
| A price off the tick size (`1400.03`), or a trigger on a `limit` order | Rejected `INVALID_ARGUMENT` | No |
| The purpose checks of a new order fail for what is left to fill (the new quantity less the filled one), see below | Rejected as a new order would be, for example `PURPOSE_WOULD_FLIP` | No |
| Over the per-order cap, as for a new order, on the whole new quantity, fills included: with 40 filled, `101` with a cap of 100; or `80` at `1400` with a value cap of 100000 (`70` is accepted) | Rejected `CAP_QUANTITY` or `CAP_VALUE` | No |
| Otherwise | The order with `modify_pending`, and the modify `pending` | Yes, once |

The modify is saved before it is sent. The broker's answer ends it and clears `modify_pending`:

| The broker | The order | The modify |
| --- | --- | --- |
| Applies it: `buy 100` at `1400` modified to quantity `80` at `1410` | Quantity `80` at `1410` | `confirmed` |
| Applies a quantity already filled: 40 filled, modified to `40`, or `50` with 50 filled while it was pending | `filled` at the new quantity | `confirmed` |
| Refuses it | Keeps its quantity and price | `rejected`, with the broker's reason |
| Refuses it after more filled than its quantity: `buy 60` being modified to `100`, 80 filled | `filled` at `60`, and the bucket ambiguous `OVERFILL` | `rejected` |

The purpose checks see what is left to fill against your platform position now, and other resting
exits as for a new order in an ambiguous bucket, but never the modified order itself. Long 100 with
a resting `close` `sell 60`: quantity `120` is rejected `PURPOSE_WOULD_FLIP` (before the cap), `100`
is accepted. With the broker long 60 in an ambiguous bucket and resting exits of 30 and 20,
modifying the 30 to `41` is rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION`, to `40` accepted. With no
fresh broker position in an ambiguous bucket, for example right after a restart before the broker
reports it again, every quantity or price modify of an exit is rejected `BROKER_POSITION_UNKNOWN`.
Modifying a resting exit of 30 to `20`, or to price `1610`, is then rejected. Until the broker
applies a modify, the order counts as the larger of its old and new quantity: a resting exit of 60
being modified to 20 still holds 60, so a new exit of 40 is rejected until then (also after a
restart, while the modify is `unknown`); and fills up to the new quantity do not make the order
`filled` before that.

A resting exit is never resized when your position changes. A full-position `close` of a long 100
stays `sell 100` after another exit of 40 fills; modifying only its price is then rejected
`PURPOSE_WOULD_FLIP`, and modifying its quantity to `60` is accepted.

A second answer for the same modify changes nothing. If the broker has not answered 10 seconds after
the modify was sent (the dispatch deadline), or the engine restarts first, the modify becomes
`unknown`. It is never sent again: the same key returns it as `unknown`. The order keeps its
confirmed quantity and price (`buy 100` at `1400` being modified to `80` stays `100` at `1400`) and
keeps `modify_pending`, so another modify is rejected `ACTION_PENDING`; a cancel is accepted and
sent. The broker's answer, if it comes later, still ends the modify: applied, the order takes
quantity `80`, the modify is `confirmed` and the order can be modified again. What to do: check the
order at your broker, and cancel it if you no longer want it. A modify recorded but never sent (the
engine stopped right after recording it) gets no answer, so it stays `unknown`.

The broker's later report of the order also ends a `pending` or `unknown` modify. A report showing
the new values confirms it: `buy 100` modified to `50`, `unknown`, then 50 filled with the broker
reporting `filled` at `50`, is `filled` at `50` and the modify `confirmed`. A final report still
showing the old values rejects it, with the final status as reason: `buy 60` being modified to
`100`, `unknown`, 80 filled, then `cancelled` at `60`, is `cancelled` at `60`, the modify `rejected`
`cancelled`, and the bucket ambiguous `OVERFILL`. A final report without the changed value leaves
the modify `unknown`; a later report with another final status then rejects it
`order_update_conflict`. A report of a live order still showing the old values leaves the modify
`unknown`, as it may come from before the broker saw the modify, and so does a report older than one
seen before (by the broker's time). After a confirmed modify, a report of the live order confirms
the next one only if newer than a report showing the confirmed values: after `100` was modified to
`80` and back to `100`, a report at `100` confirms the second modify only once newer than one at
`80` (none counts until one at `80` is seen). A modify open across a restart is treated the same:
`buy 100` modified to `80`, `unknown`, restarted, is confirmed by a report at `80` only after one at
`100`.
