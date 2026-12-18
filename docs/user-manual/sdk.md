# Python SDK

Status: **Available**. These are functions and types of the `tradingplatform` package that you
can use today. The [sync client](#sync-client) and [async client](#async-client) speak the engine's
strategy protocol, but the engine does not accept strategy connections yet, so nothing raises the
errors below yet.

## Values: prices

Prices are Python `decimal.Decimal` values with the platform's rules (see
[Prices and quantities](orders.md#prices-and-quantities)): at most four decimal places, never
rounded, and from `-922337203685477.5808` to `922337203685477.5807`. The engine uses the same
rules, checked by the same test vectors.

```python
from decimal import Decimal
from tradingplatform import format_decimal, parse_decimal

parse_decimal("100.0500")          # Decimal("100.05")
format_decimal(Decimal("1E+2"))    # "100"
format_decimal(Decimal("-0.00"))   # "0"
```

`parse_decimal` accepts only plain text: an optional `-`, digits, and optionally `.` with one to
four digits. `format_decimal` writes the shortest form. A bad value raises `DecimalError`, a
`ValueError` whose `kind` says what is wrong; a value that is both malformed and too large is
reported as `syntax`. A wrong type, such as a `float` or a `str` where a `Decimal` is expected,
raises `TypeError`, so nothing is ever rounded silently.

| Call | Result |
| --- | --- |
| `parse_decimal("1.00005")` or `parse_decimal("+1")` | `DecimalError`, kind `syntax` |
| `parse_decimal("922337203685477.5808")` | `DecimalError`, kind `overflow` |
| `format_decimal(Decimal("1.00005"))` or `format_decimal(Decimal("NaN"))` | `DecimalError`, kind `syntax` |
| `format_decimal(Decimal("1E+15"))` | `DecimalError`, kind `overflow` |

Arithmetic that must stay within these rules uses the checked helpers. They raise `DecimalError`
(kind `overflow`) instead of producing a value the engine would refuse. The factor of
`mul_decimal` must be an `int` (not a `bool`).

| Call | Result |
| --- | --- |
| `add_decimal(Decimal("922337203685477.5807"), Decimal("0.0001"))` | `DecimalError`, kind `overflow` |
| `sub_decimal(Decimal("100.05"), Decimal("0.05"))` | `Decimal("100")` |
| `mul_decimal(Decimal("100.05"), 3)` | `Decimal("300.15")` |
| `is_multiple_of(Decimal("100.05"), Decimal("0.05"))` | `True` |
| `is_multiple_of(Decimal("100.03"), Decimal("0.05"))` | `False` |
| `is_multiple_of(Decimal("1"), Decimal("0"))` | `False`: a step of zero or less never matches |

## Values: types

Choices are string enums whose values are the lower-case names: `str(Side.BUY)` is `"buy"` and
`str(OrderType.SL_M)` is `"sl_m"`.

| Enum | Values |
| --- | --- |
| `Side` | `buy`, `sell` |
| `OrderType` | `market`, `limit`, `sl`, `sl_m` |
| `Product` | `intraday`, `delivery`, `normal` |
| `Purpose` | `order`, `close`, `stoploss`, `target` |
| `OrderStatus` | `pending_submit`, `working`, `partially_filled`, `filled`, `rejected`, `cancelled`, `expired`, `unknown` |
| `OrderScope` | `strategy` (your orders), `operator` (Square off orders) |
| `AmbiguityReason` | `external_fill`, `position_mismatch`, `overfill` |
| `ModifyStatus` | `pending`, `confirmed`, `rejected` (by the broker), `unknown` (no broker answer in time: the order keeps its values) |

`OrderStatus.is_terminal` is true for `filled`, `rejected`, `cancelled` and `expired`. `unknown` is
not final: the order may still exist at the broker.

The SDK builds these immutable values from engine messages; changing a field raises
`dataclasses.FrozenInstanceError`. Only prices are checked on creation; the rest uses type hints.

| Type | Fields |
| --- | --- |
| `Instrument` | `id`, checked like an order's instrument id: `Instrument("NSE:INFY")` works, `Instrument("nse:infy")` raises `ValueError` |
| `Bucket` | `account`, `instrument`, `product` |
| `Order` | `engine_order_id`, `revision`, `scope`, `request_key`, `bucket`, `side`, `order_type`, `purpose`, `quantity`, `price`, `trigger_price`, `status`, `filled_quantity`, `broker_order_id`, `reject_reason`, `cancel_pending`, `cancel_unconfirmed`, `modify_pending`, `last_modify` (the latest `Modify`, `None` if never modified) |
| `Modify` | One modify: `request_key`, `status`, `quantity`, `price`, `trigger_price` (as requested, `None` if not changed), `reject_reason` (set only when `rejected`) |
| `Modified` | What a modify returns: `order`, and `action`, that modify key's own `Modify` |
| `Fill` | `broker_fill_id`, `engine_order_id` (`None` for an external fill), `bucket`, `side`, `quantity`, `price`, `provider_ns`, `overfill` |
| `Tick` | `instrument`, `last_price`, `provider_ns` |
| `Position` | `bucket`, `revision`, `platform_net` (signed, from the platform's own fills), `broker_net` (the broker's latest position, `None` until it reports one), `ambiguous`, `reason` (set only when ambiguous) |

Prices in these types follow the price rules above: a `Decimal` with more than four places raises
`DecimalError`, and a `float` or `str` raises `TypeError`. An absent price (for example `price` of
a `market` order) is `None`. A broker rejection is an `Order` with status `rejected` and a
`reject_reason`, not an exception.

## Errors and what to do

Every error from talking to the engine is a `TradingError`. The table says whether the engine
recorded anything, which decides what you may do next.

| Error | Recorded? | What to do |
| --- | --- | --- |
| `NotAccepted` | No, except possibly for code `internal` | Read `code` (an `ErrorCode`, e.g. `key_conflict`, `cap_value`, `busy`, `action_pending`) and `message`. Fix the cause, then send again: sent unchanged, it gets the same refusal (for `busy` and `action_pending`, until the cause clears). For `internal`, check with `get_order(request_key)` (for a modify or cancel, `get_order(engine_order_id)`) before sending again. |
| `AlgoStopped` | No | Stop sending orders. The deployment stays stopped until the operator starts it again. |
| `NotStarted` | No | The deployment is not active; the operator must start it. |
| `ProtocolIncompatible` | No | Use an SDK and engine with the same major protocol version. |
| `OutcomeUnknown` | Maybe | The order (or the modify or cancel) may exist, and the SDK never resends it. Submit: retry with the same request key (never a new one) or call `get_order(request_key)`. Modify or cancel: call `get_order(engine_order_id)`; retrying a cancel, or a modify with the same modify key (it replays that key's own action), is safe. |
| `ConnectionClosed` | No: the request was not sent, or it only reads (such as `get_order`) | Reconnect (unless only a read timed out), then send it again. An order command (submit, modify or cancel) that times out or loses its connection raises `OutcomeUnknown` instead, even if it was never written. |
| An `Order` with status `rejected` | Yes | Not an exception: the broker refused a recorded order. Read `reject_reason`; the order is final. |

`AlgoStopped`, `NotStarted` and `ProtocolIncompatible` are kinds of `NotAccepted` with a fixed
`code`, so `except NotAccepted` catches them too. `OutcomeUnknown` is not a `NotAccepted`; it keeps
the `request_key` and, for a modify or cancel, the `engine_order_id`, e.g.
`OutcomeUnknown("entry-1").request_key` is `"entry-1"`. The text of
`NotAccepted(ErrorCode.ACTION_PENDING, "modify pending")` is `"action_pending: modify pending"`.

`DecimalError` is not a `TradingError`: it is a `ValueError` raised for a bad value before
anything reaches the engine.

## Sync client

`Client` is the default style: plain blocking calls, no `asyncio`. It behaves identically to the
[async client](#async-client), with the same arguments, return values, errors, timeouts and
environment defaults, each call returning once its reply has come.

`Client.connect(path, strategy_id, deployment_id, timeout=15)` reads a left-out argument from
`TP_STRATEGY_SOCKET`, `TP_STRATEGY_ID` or `TP_DEPLOYMENT_ID`; one set in neither raises
`ValueError`, e.g. `"TP_DEPLOYMENT_ID is not set"`. Leaving the `with` block (or `close()`)
closes the connection.

```python
from tradingplatform import Client

with Client.connect(deployment_id="dep-2") as client:     # the other two from the environment
    order = client.get_order("entry-1")                    # the same order as get_order(1)
    order.status, order.engine_order_id                    # OrderStatus.WORKING, 1
```

**Orders.** `submit`, `close_position`, `modify` and `cancel` take the same arguments as the async
client's and return the same values; the [async client](#async-client) explains each.

```python
from decimal import Decimal
from tradingplatform import Instrument, OrderType, OutcomeUnknown, Product, Side

INFY = Instrument("NSE:INFY")
order = client.submit(
    "entry-1", INFY, Side.BUY, 10, Product.INTRADAY, OrderType.LIMIT, price=Decimal("100.05")
)
client.close_position("exit-1", INFY, Side.SELL, Product.INTRADAY)  # market, purpose close
result = client.modify(1, "move-1", price=Decimal("101.50"))  # quantity stays 10
result.order.price, result.action.status                   # Decimal("101.5"), ModifyStatus.CONFIRMED
client.cancel(1).status                                    # OrderStatus.CANCELLED
```

A refusal raises `NotAccepted`: sending `"entry-1"` again with quantity 20 gets code
`key_conflict`; code `busy` records nothing, so the same request key can be sent again later.

**Timeouts.** Each call waits at most `timeout` seconds, 15 by default. A `get_order` that times
out raises `ConnectionClosed` and the connection stays open. An order command that times out
raises `OutcomeUnknown`: look the order up by `lost.request_key` (here `"entry-1"`) before sending
it again with the same key. Nothing is sent again by itself. If the engine has stopped reading, the
wait to be written counts toward the timeout: a `get_order` not yet written raises
`ConnectionClosed` saying "not sent", and an order command still raises `OutcomeUnknown`.

```python
try:
    client.submit("entry-1", INFY, Side.BUY, 10, Product.INTRADAY)
except OutcomeUnknown as lost:
    client.get_order(lost.request_key)                     # OrderStatus.WORKING: it was recorded
```

**Connection loss.** The client reads the socket only during a call, so a dropped connection is
noticed at your next call: it and every later call but `reconnect()` raise `ConnectionClosed`
saying "not sent", as the async client does. Use a `Client` from one thread at a time.

**Snapshot and reconnect.** `snapshot()` and `reconnect()` work as in the async client: the SDK
never reconnects by itself, and `reconnect()` returns a snapshot that sweeps the orders you had,
each read again with `get_order`. After `close()`, every call except `reconnect()` raises
`ConnectionClosed` saying "not sent"; `reconnect()` connects again.

```python
# "a" (engine order id 1) and "b" (2) were submitted earlier; b filled while disconnected
try:
    client.get_order("a")
except ConnectionClosed:
    snapshot = client.reconnect()
    snapshot.orders[0].request_key, snapshot.unknown       # "a", ()
    [(o.engine_order_id, o.status) for o in snapshot.swept]  # [(2, OrderStatus.FILLED)]
```

**Ticks.** `subscribe`, `latest_tick` and `wait_for_update` take the same arguments and return the
same values as in the async client (its **Ticks** paragraph explains them), and `reconnect()`
subscribes again the same way: an instrument the engine refuses is dropped from the subscription
and listed in the snapshot's `unsubscribed`, and the reconnect still succeeds. Keep the socket
read: the client reads it only during a call, and for a connection that is not reading the engine
buffers at most 4 MiB, dropping the ticks that do not fit and closing the connection when an order,
fill or position event does not fit. So never go without a call for longer than about 4 MiB divided
by the rate of incoming tick bytes. The engine reports dropped ticks as a `TicksDropped` event,
seen only through `events()`; without it `latest_tick` can be stale unnoticed. A close shows as
`ConnectionClosed` on the next call, and `reconnect()` continues. Wait with `wait_for_update` or
`events()`, and between other work call `wait_for_update(timeout=0)` or loop over
`events(timeout=0)`: each reads what was waiting when called (up to the 4 MiB cap), then returns
without waiting.

```python
client.subscribe(INFY)                                     # (INFY,)
client.subscribe(TCS, INFY)                                # (INFY, TCS)
client.latest_tick(INFY)                                   # Tick(INFY, Decimal("100.05"), 5)
client.wait_for_update([INFY])                             # frozenset({INFY}): it had ticked
client.wait_for_update(timeout=0)                          # frozenset({TCS}): read, no wait
client.wait_for_update(timeout=0.01)                       # frozenset(): nothing ticked
client.reconnect().unsubscribed                            # (TCS,) once the engine refuses TCS
```

**Events.** `events()` is a plain iterator giving the async client's events in the same order, and
raising `AlgoStopped` and `ConnectionClosed` as it does (its **Events** paragraph explains them); it
holds events from its first call on. With nothing held, iterating reads the socket until an event
comes, waiting without limit as in the async client. `events(timeout=...)` bounds that: `timeout`
seconds after the call the iterator stops reading, and it ends once it has given the events held.
Events that come later, say during your other calls, are held for your next `events()`, so
`events(timeout=0)` gives what has come and ends at once.
Use one consumer, as in the async client: calling `events()` while an iterator it returned is
unfinished and still referenced raises `RuntimeError`. Once that iterator is closed (its `close()`,
or a `for` loop that breaks off and drops it), the events held are discarded and `events()` holds
them only from its next call, which reads what was waiting as the first call does. An iterator
closed before its first item counts as closed too (held until the next `events()` discards them).
An iterator that ends by its timeout, or by raising, is not closed: events are still held for your
next `events()`, and a full buffer then closes the connection on an order, fill or position event,
so keep calling `events()` or break off after an item.

```python
for event in client.events():                              # waits for each event
    if isinstance(event, Order):
        event.engine_order_id, event.revision              # 1, 2
list(client.events(timeout=0))                             # [Tick(INFY, Decimal("100"), 1)]
for event in client.events(timeout=0):                     # a tick had come
    break                                                  # closed: holding stops until the next events()
```

**Slow consumer.** As in the async client, `events()` holds at most `client.events_buffer` unread
events (10,000). A tick that does not fit, and the engine's own `TicksDropped`, are counted and
given as one `TicksDropped` once there is room; the connection stays open. An order, fill or
position event that does not fit closes the connection (the call reading it fails as on connection
loss), and `events()` gives the events it holds, then raises `ConnectionClosed` (`events() buffer
full`), even if later connections closed normally. Then `reconnect()` and use its snapshot; a fill
that did not fit is not recovered.

```python
client.events_buffer = 2
events = client.events()                                   # then ticks at 1, 2, 3 and 4 arrive
[next(events) for _ in range(3)]                           # ticks at 1 and 2, TicksDropped(2)
```

## Async client

`AsyncClient` is one strategy's connection to the engine, for `asyncio` code. It places,
modifies and cancels orders, closes positions, looks orders up and receives ticks and events.
`AsyncClient.connect(path, strategy_id, deployment_id)` opens the engine's strategy socket and
says hello. An argument you leave out is read from the environment, where the platform sets it
when it starts your strategy: `TP_STRATEGY_SOCKET`, `TP_STRATEGY_ID` and `TP_DEPLOYMENT_ID`. A
value that is in neither raises `ValueError`, e.g. `"TP_DEPLOYMENT_ID is not set"`. If the engine
refuses the hello, `connect` closes the connection and raises the refusal, e.g.
`ProtocolIncompatible` (see [Errors and what to do](#errors-and-what-to-do)).

```python
client = await AsyncClient.connect()                       # all three from the environment
client = await AsyncClient.connect(deployment_id="dep-2")  # the other two from the environment
client = await AsyncClient.connect(path, "s1", "d1")       # the socket path, then both ids
```

Place an order, look it up by your request key (a `str`) or its engine order id (an `int`), and
close the full position by leaving out the quantity. `close_position` sends a `market` order with
purpose `close`; you give the side, which must oppose the platform position. Leaving the
`async with` block (or calling `close()`) closes the connection.

```python
from decimal import Decimal
from tradingplatform import (
    AsyncClient, ErrorCode, Instrument, NotAccepted, OrderType, OutcomeUnknown, Product, Side
)

INFY = Instrument("NSE:INFY")

async with await AsyncClient.connect() as client:
    order = await client.submit(
        "entry-1", INFY, Side.BUY, 10, Product.INTRADAY, OrderType.LIMIT, price=Decimal("100.05")
    )
    order.status, order.engine_order_id                    # OrderStatus.WORKING, 1
    await client.get_order("entry-1")                      # the same order; so is get_order(1)
    await client.close_position("exit-1", INFY, Side.SELL, Product.INTRADAY)
```

A refusal raises the error from [Errors and what to do](#errors-and-what-to-do): for example
`NotAccepted` with code `busy`, or `AlgoStopped` (the engine then closes the connection).

`modify` changes a working order, named by its engine order id. Give each modify a request key of
its own (modify keys are kept apart from order keys) and only the values to change: the others
stay as they are. It returns a `Modified`: the `order`, and `action`, this modify key's own
outcome. Sending the same modify key and values again changes nothing and returns that key's own
action, even after a later modify; `order.last_modify` is always the order's latest one. A broker
refusing the change is not an exception: `action.status` is `ModifyStatus.REJECTED`, with the
broker's `action.reject_reason`, and the order keeps its values. `ModifyStatus.UNKNOWN` means the
broker did not answer by the engine's deadline: the order keeps its last confirmed values and
`modify_pending`, and nothing is resent.

`cancel` takes the engine order id and returns the order; cancelling an order that is already
final returns it unchanged. A refused modify or cancel raises `NotAccepted`, for example with code
`not_modifiable` (the order is final, `pending_submit` or `unknown`), `action_pending` (a modify
is still pending; for a modify, also a cancel), `not_cancellable` (`pending_submit` or
`unknown`), `key_conflict` (the modify key was used with other values or another order),
`unknown_order` or `busy`; or `AlgoStopped`, as for orders.

```python
result = await client.modify(1, "move-1", price=Decimal("101.50"))  # quantity stays 10
result.order.price, result.action.status                   # Decimal("101.5"), ModifyStatus.CONFIRMED
order = (await client.modify(1, "move-2", quantity=20)).order  # price stays 101.5
again = await client.modify(1, "move-1", price=Decimal("101.50"))  # changes nothing
again.action.request_key, again.order.last_modify.request_key  # "move-1", "move-2"
order = await client.cancel(1)
order.status                                               # OrderStatus.CANCELLED
```

**Timeouts.** Each request waits at most `timeout` seconds for its reply, 15 by default (set it
with `connect(timeout=...)`). The engine answers an order within its 10 second dispatch deadline,
with status `unknown` if the broker has not confirmed it by then, so the timeout only expires when
the engine itself is not answering. An order command (`submit`, `close_position`, `modify`,
`cancel`) that times out raises `OutcomeUnknown`; a `get_order` that times out raises
`ConnectionClosed`, and the connection stays open for your next request. For a modify or cancel,
`lost.engine_order_id` names the order (`lost.request_key` is the modify key, `""` for a cancel):
check it with `get_order(lost.engine_order_id)`. The SDK never sends a request again by itself. For
a submit, look the order up, then retry with the same request key if it is not there. For a
modify, send it again with the same modify key and values: that replays the key's own outcome, or
makes the change if the first never arrived. For a cancel, send the cancel again.

```python
try:
    await client.submit("entry-1", INFY, Side.BUY, 10, Product.INTRADAY)
except OutcomeUnknown as lost:
    try:
        order = await client.get_order(lost.request_key)   # never use a new key here
    except NotAccepted as missing:
        if missing.code is not ErrorCode.UNKNOWN_ORDER:
            raise
        order = await client.submit("entry-1", INFY, Side.BUY, 10, Product.INTRADAY)  # same key
```

If the engine has stopped reading, the time a request waits to be written counts toward its
timeout too. A `get_order` that times out before it is written raises `ConnectionClosed` and was
not sent; an order command still raises `OutcomeUnknown`, to be safe.

**Connection loss.** When the connection drops, a `get_order` still waiting raises
`ConnectionClosed`, saying "not sent" if it was still waiting to be written. After that every call
raises `ConnectionClosed` without sending anything; call `reconnect()` to continue.

**Snapshot.** `connect` takes a snapshot after the hello; `snapshot()` takes one at any time. It
returns a `Snapshot`: `orders`, the engine's non-final orders; `positions`, a `Position` per
bucket (each the newest version seen); and `swept`, the orders you had that the engine no longer
lists, each read again with `get_order`. If such a read fails, `snapshot()` raises and the next
snapshot reads that order again.

`unknown` lists the orders you had that the engine answered with `unknown_order` when read again:
it has lost them (for example after a restart that lost its state). Each is your last cached
view; the client then forgets it and does not read it again. Its outcome is unknown: it may still
be working, filled or cancelled at the broker. Check it with the broker or your operator; never
submit it again blindly. Each is reported by one `snapshot()` only, the one that forgets it: if
several tasks call `snapshot()`, each should handle `unknown`.

```python
snapshot = await client.snapshot()
snapshot.orders[0].request_key, snapshot.swept, snapshot.unknown  # "a", (), ()
```

**Reconnect.** The SDK never reconnects by itself: call `reconnect()`. It closes the connection if
still open (requests still waiting fail as on connection loss; none is sent again), connects with
the same arguments, says hello and returns `snapshot()`, which sweeps the orders the client knew.
If the engine has restarted, what the client knew is replaced by the snapshot (versions start
over) and those orders are still swept. If `reconnect()` raises, the client is closed; retry it.
Until `reconnect()` has returned, requests from other tasks raise `ConnectionClosed` unsent, and
a `snapshot()` still sweeping when the engine turns out to have restarted raises `ConnectionClosed`;
take a new one. Concurrent `reconnect()` calls take turns. `close()` stops every `reconnect()` in
progress or waiting for its turn: each raises `ConnectionClosed` and the client stays closed. A
`reconnect()` called after `close()` has returned connects. A subscription belongs to a
connection, so `reconnect()` subscribes again to every instrument you subscribed, before the
snapshot; it sends no order command again. An instrument the engine no longer knows (a restarted
engine) is dropped from the subscription and listed in the snapshot's `unsubscribed` (empty
otherwise); the reconnect still succeeds.

```python
try:
    await client.get_order("a")
except ConnectionClosed:
    snapshot = await client.reconnect()
    [(o.engine_order_id, o.status) for o in snapshot.swept]  # [(2, OrderStatus.FILLED)]
```

**Ticks.** `subscribe(*instruments)` adds instruments to the connection's tick subscription and
returns the whole subscription. Order, fill and position events need no subscription. An
instrument the engine does not know, or none at all, raises `NotAccepted` with code
`invalid_argument`, and nothing is added. `latest_tick(instrument)` returns the last `Tick`
received, or `None` if none has come yet, whether you subscribed or not. It keeps its value while
disconnected; a `reconnect()` to a restarted engine clears it.

`wait_for_update(instruments=None, timeout=None)` returns the instruments (of those given, else
any) that ticked since it last returned them, waiting up to `timeout` seconds for one if there
are none; after the timeout it returns an empty set. A tick that came before the call counts, so
none is missed between two calls. Then read the values with `latest_tick`. It raises
`ConnectionClosed` when not connected, or when the connection is lost or closed while it waits;
updates not yet returned are kept across a `reconnect()` to the same engine, dropped if the engine
restarted.

```python
await client.subscribe(INFY)                               # (INFY,)
await client.subscribe(TCS, INFY)                          # (INFY, TCS)
await client.wait_for_update([INFY])                       # frozenset({INFY})
client.latest_tick(INFY)                                   # Tick(INFY, Decimal("100.05"), 5)
await client.wait_for_update(timeout=0.01)                 # frozenset(): nothing ticked
```

**Events.** `events()` gives the engine's events in order: a `Tick` for each subscribed instrument,
an `Order` or `Position` when one changes (only a newer revision than its last event, even if a
request's reply already returned that revision), a `Fill`, and `TicksDropped(count)` when ticks were
dropped. It holds events from its first call on, across reconnects; the caches (`latest_tick`, the
orders and positions) are updated whether you call it or not. Use one consumer: calling `events()`
while an iterator it returned is unfinished and still referenced raises `RuntimeError`. Once that
iterator is closed (`aclose()`, or a loop that breaks off and drops it), the events held are
discarded and `events()` holds them only from its next call. An iterator closed before its first
`anext()` ran counts as closed too: `aclose()` on it, or that `anext()` cancelled before it started
(by `task.cancel()`, or a `TaskGroup` sibling failing first). When the deployment is stopped it
raises `AlgoStopped` (`NotAccepted` for an engine error not tied to a request; the engine then
closes the connection). After the last event of a connection that was lost, closed or reconnected it
raises `ConnectionClosed`, once: call `reconnect()` if needed, then `events()` again, which keeps
the events held. Once the iterator has started, a cancelled `anext()` (say under `asyncio.timeout`)
also ends it: call `events()` again, nothing is lost. Until you close the iterator, unread events
keep accumulating: after it ends by an error or a cancel, they are held until the next `events()`,
and a full buffer then closes the connection on an order, fill or position event. Called while a
`reconnect()` is in progress it waits for it; called with nothing held and no connection, its first
`anext()` raises `ConnectionClosed`. Only the last unread `ConnectionClosed`, and engine error, is
held, so a client that reconnects without reading holds at most one; it says `events() buffer full`
if any connection it stands for overflowed.

`events()` holds at most `client.events_buffer` events (10,000) you have not read. As the engine
does with its own buffer, a tick that does not fit is dropped and counted, reported as
`TicksDropped` once there is room; an order, fill or position event that does not fit closes the
connection, so `events()` raises `ConnectionClosed` (`events() buffer full`) after the events it
holds, and requests still waiting fail as on connection loss. Then `reconnect()`: its snapshot has
the current orders and positions, but a fill that did not fit is not recovered (the snapshot gives
each order's filled quantity, not its fills).

```python
events = client.events()
async for event in events:
    if isinstance(event, Tick):
        event.last_price                                   # Decimal("101")
    elif isinstance(event, Order):
        event.engine_order_id, event.revision              # 1, 2
```
