"""Asyncio strategy client: Unix-socket I/O around the sans-IO Session, which does the protocol."""

import asyncio
import contextlib
import dataclasses
import inspect
import os
import weakref
from collections.abc import AsyncGenerator, Iterable
from decimal import Decimal

from google.protobuf.message import Message

from tradingplatform import errors, session, values
from tradingplatform._proto.tp.v1 import bus_pb2
from tradingplatform.session import FrameBuffer, ReplyReady, Session, TicksDropped, WireError
from tradingplatform.values import (
    Fill,
    Instrument,
    Modified,
    Order,
    OrderType,
    Product,
    Purpose,
    Side,
    Tick,
)

DEFAULT_TIMEOUT = 15.0
"""Seconds to wait for a reply: longer than the engine's 10 s dispatch deadline, so the engine
normally answers first (an order it could not confirm by then is UNKNOWN)."""

EVENTS_BUFFER = 10_000
"""Events held for events() unread. As the engine does with its own buffer (ADR-0005), a tick that
does not fit is dropped and counted, as is the engine's TicksDropped (then TicksDropped), and an
order, fill or position event that does not fit closes the connection: reconnect() and take the
snapshot it returns. A ConnectionClosed or engine error not yet read is held apart and replaced by
the next one of its kind."""

type EventValue = Tick | Order | Fill | values.Position | TicksDropped
type _Held = EventValue | errors.TradingError


def _setting(value: str | None, variable: str) -> str:
    value = os.environ.get(variable) if value is None else value
    if not value:
        raise ValueError(f"{variable} is not set")
    return value


class AsyncClient:
    """One strategy connection. A request without a reply within timeout seconds, or lost with the
    connection, raises OutcomeUnknown for an order command (submit, close_position, modify, cancel),
    even one not yet written, and ConnectionClosed for a read (get_order); nothing is ever resent.
    Once closed, every request raises ConnectionClosed without being sent: call reconnect()."""

    def __init__(self, path: str, strategy_id: str, deployment_id: str, timeout: float) -> None:
        self.timeout = timeout
        self._session = Session()  # kept across reconnects
        self._path, self._ids = path, (strategy_id, deployment_id)
        self._waiting: dict[int, asyncio.Future[ReplyReady]] = {}
        self._closed = True
        self._task: asyncio.Task[None] | None = None
        self._send_lock = asyncio.Lock()  # one request at a time drains, then writes
        self._open_lock = asyncio.Lock()
        self._opener: asyncio.Task[object] | None = None  # the reconnect() still opening
        self._closes = 0  # close() calls
        self._opened = 0  # connections opened
        self._subscription: dict[Instrument, None] = {}  # subscribed again by reconnect()
        self._updated: set[Instrument] = set()  # ticked, not yet returned by wait_for_update()
        self._wake = asyncio.Event()  # set on each event and on connection loss
        self.events_buffer = EVENTS_BUFFER
        self._events: session.EventsHeld | None = None
        self._consumer: weakref.ref[AsyncGenerator[EventValue]] | None = None

    @classmethod
    async def connect(
        cls,
        path: str | None = None,
        strategy_id: str | None = None,
        deployment_id: str | None = None,
        timeout: float = DEFAULT_TIMEOUT,
    ) -> AsyncClient:
        """Connects, says Hello and takes a snapshot(); a missing argument is read from
        TP_STRATEGY_SOCKET, TP_STRATEGY_ID or TP_DEPLOYMENT_ID (ValueError if not set either)."""
        path = _setting(path, "TP_STRATEGY_SOCKET")
        ids = _setting(strategy_id, "TP_STRATEGY_ID"), _setting(deployment_id, "TP_DEPLOYMENT_ID")
        client = cls(path, *ids, timeout)
        await client.reconnect()
        return client

    async def reconnect(self) -> values.Snapshot:
        """Never automatic. Closes the connection if open (requests still waiting fail as on
        connection loss; none is resent), connects with the same arguments, says Hello and returns
        snapshot(). The caches are kept, but replaced by the snapshot if the engine restarted (a
        new engine instance). Until it returns, other tasks' requests are refused, not sent.
        Concurrent calls take turns. A close() stops every reconnect() in progress or queued (it
        raises ConnectionClosed); a reconnect() called after close() connects. If this raises,
        the client is closed: reconnect() again. Every instrument subscribe() added is subscribed
        again, before the snapshot (a subscription belongs to a connection); one the engine no
        longer knows is dropped and reported in the snapshot's unsubscribed."""
        closes = self._closes  # a close() from now on, even while queued below, stops this one
        async with self._open_lock:
            self._opener = asyncio.current_task()  # others' requests unsent until swept (this task)
            try:
                await self._abort()
                if self._closes != closes:  # before opening a socket for nothing
                    raise errors.ConnectionClosed("closed while reconnecting")
                reader, self._writer = await asyncio.open_unix_connection(self._path)
                if self._closes != closes:  # close() was called while opening
                    self._writer.transport.abort()
                    raise errors.ConnectionClosed("closed while reconnecting")
                self._closed = False
                self._task = asyncio.create_task(self._read(reader))
                self._opened += 1
                await self._call(self._session.hello(*self._ids))
                self._updated.intersection_update(self._session.ticks)  # a restart cleared ticks
                unsubscribed = await self._subscribe_again()
                snapshot = await self.snapshot()
                if self._closes != closes:  # close() ran after the last reply; no await to return
                    raise errors.ConnectionClosed("closed while reconnecting")
                for instrument in unsubscribed:  # only now: a failed reconnect() reports them
                    del self._subscription[instrument]
                self._updated.difference_update(unsubscribed)
            except BaseException:
                await self._abort()  # not close(): a reconnect() queued behind this one still runs
                raise
            finally:
                self._opener = None
            return dataclasses.replace(snapshot, unsubscribed=unsubscribed)

    async def close(self) -> None:
        """Closes the connection at once; requests still waiting fail as on connection loss."""
        self._closes += 1  # also stops a reconnect() in progress or queued
        await self._abort()

    async def _abort(self) -> None:
        self._closed = True
        if self._task is not None:
            self._writer.transport.abort()  # close() would wait for an engine that is not reading
            await asyncio.wait({self._task})  # a bug in the read task is left to asyncio to report

    async def __aenter__(self) -> AsyncClient:
        return self

    async def __aexit__(self, *exc_info: object) -> None:
        await self.close()

    async def submit(
        self,
        request_key: str,
        instrument: Instrument,
        side: Side,
        quantity: int | None,
        product: Product,
        order_type: OrderType = OrderType.MARKET,
        *,
        price: Decimal | None = None,
        trigger_price: Decimal | None = None,
        purpose: Purpose = Purpose.ORDER,
    ) -> Order:
        """Places an order; the same request_key and parameters return the existing order."""
        args = request_key, instrument, side, quantity, product, order_type
        return await self._order(
            session.submit_order(*args, price=price, trigger_price=trigger_price, purpose=purpose)
        )

    async def close_position(
        self,
        request_key: str,
        instrument: Instrument,
        side: Side,
        product: Product,
        quantity: int | None = None,
    ) -> Order:
        """A MARKET order with purpose CLOSE; side must oppose the platform position. No quantity
        closes the full platform position, as fixed when the engine accepts it."""
        purpose = Purpose.CLOSE
        return await self.submit(request_key, instrument, side, quantity, product, purpose=purpose)

    async def modify(
        self,
        engine_order_id: int,
        request_key: str,
        *,
        quantity: int | None = None,
        price: Decimal | None = None,
        trigger_price: Decimal | None = None,
    ) -> Modified:
        """Changes a working order; a value left out stays unchanged. request_key names this modify
        (its own namespace, apart from order keys); sent again, it changes nothing more and returns
        this key's own action. A broker rejection is action.status REJECTED, not an exception."""
        prices = dict(price=price, trigger_price=trigger_price)
        body = session.modify_order(engine_order_id, request_key, quantity=quantity, **prices)
        reply = await self._call(self._session.new_request(body))
        if reply.order is None or reply.action is None:  # the Session gives both, else an error
            raise RuntimeError("modify reply without an order and its action")
        return Modified(reply.order, reply.action)

    async def cancel(self, engine_order_id: int) -> Order:
        """Cancels an order; a final order, or one with a cancel pending, is returned unchanged."""
        return await self._order(session.cancel_order(engine_order_id))

    async def get_order(self, order: int | str) -> Order:
        """By engine order id (int) or request key (str)."""
        return await self._order(session.get_order(order))

    async def snapshot(self) -> values.Snapshot:
        """Refreshes the caches from the engine: its non-final orders and positions; cached
        orders the engine no longer lists are each read again with get_order (swept). One the
        engine does not know (UNKNOWN_ORDER) leaves the caches and is reported in unknown, as last
        cached. Any other failed read raises; every order not yet reported is swept again by the
        next snapshot()."""
        instance = self._session.engine_instance
        reply = await self._call(self._session.new_request(bus_pb2.SnapshotRequest()))
        swept, unknown = list[Order](), list[int]()
        for order_id in reply.stale_orders:
            try:
                swept.append(await self.get_order(order_id))
            except errors.NotAccepted as error:
                if error.code is not errors.ErrorCode.UNKNOWN_ORDER:
                    raise
                unknown.append(order_id)  # forgotten only once reported, below
        if self._session.engine_instance != instance:  # the caches were cleared meanwhile
            raise errors.ConnectionClosed("reconnected to a restarted engine during snapshot()")
        return self._session.snapshot(reply, swept, unknown)

    async def subscribe(self, *instruments: Instrument) -> tuple[Instrument, ...]:
        """Adds instruments to this connection's tick subscription; returns the whole subscription.
        None, or an instrument the engine does not know, raises NotAccepted INVALID_ARGUMENT and
        adds nothing. Order, fill and position events need no subscription."""
        reply = await self._call(self._session.new_request(session.subscribe(instruments)))
        subscription = session.subscription_from_proto(reply.envelope.subscribe_result.subscription)
        self._subscription.update(dict.fromkeys(subscription))
        return subscription

    async def _subscribe_again(self) -> tuple[Instrument, ...]:
        """Subscribes again to the subscription. The engine refuses all of it for one unknown
        instrument; then instrument by instrument: the refused are returned, still subscribed."""
        if not self._subscription or not await self._refused(*self._subscription):
            return ()
        return tuple([i for i in list(self._subscription) if await self._refused(i)])

    async def _refused(self, *instruments: Instrument) -> bool:
        """Subscribes to instruments; True if the engine refuses them as INVALID_ARGUMENT."""
        try:
            await self.subscribe(*instruments)
        except errors.NotAccepted as error:
            if error.code is not errors.ErrorCode.INVALID_ARGUMENT:
                raise
            return True
        return False

    def latest_tick(self, instrument: Instrument) -> Tick | None:
        """The last tick received for instrument; None before any, subscribed or not. Kept while
        disconnected; cleared by a reconnect() to a restarted engine."""
        return self._session.ticks.get(instrument)

    async def wait_for_update(
        self, instruments: Iterable[Instrument] | None = None, timeout: float | None = None
    ) -> frozenset[Instrument]:
        """The instruments (of those given, else any) ticked since wait_for_update() last returned
        them, waiting for one for up to timeout seconds (None: no limit); empty after the timeout.
        A tick that came before the call counts, so none is missed between calls. Raises
        ConnectionClosed when not connected, or if the connection is lost while waiting (a
        reconnect() in progress is waited for first). Read the values with latest_tick()."""
        connection = await self._connection()
        wanted = None if instruments is None else frozenset(instruments)
        try:
            async with asyncio.timeout(timeout):
                while not (hit := self._updated if wanted is None else self._updated & wanted):
                    self._wake.clear()
                    await self._wake.wait()
                    if self._closed or self._opened != connection:
                        raise errors.ConnectionClosed("connection lost while waiting for an update")
        except TimeoutError:
            return frozenset()
        self._updated -= (updated := frozenset(hit))
        return updated

    def events(self) -> AsyncGenerator[EventValue]:
        """Bus events in order: Tick (subscribed instruments), Order, Fill, Position and
        TicksDropped, buffered from the first call to events() on, across reconnects. Raises
        AlgoStopped when the deployment is stopped (NotAccepted: an engine error for no request;
        the engine closes the connection after either), and ConnectionClosed after the last event of
        a connection that was lost, closed or reconnected; call events() again after reconnect().
        Raises ConnectionClosed at the first anext() when not connected and nothing is held. One
        consumer: RuntimeError while an iterator it returned is unfinished and still referenced.
        Once that iterator is closed (aclose(), or a loop that breaks off and drops it), events()
        buffers anew from its next call. An iterator closed before its first anext() ran (aclose(),
        or that anext() cancelled before it started) counts as closed. An error, or a cancelled
        anext() once started, ends the iterator without closing it: events() again keeps the events
        held, which accumulate until then. See EVENTS_BUFFER for a consumer that falls behind."""
        current = self._consumer() if self._consumer is not None else None
        if current is not None and inspect.getasyncgenstate(current) != inspect.AGEN_CLOSED:
            raise RuntimeError("events() already has a consumer")
        if self._consumer is not None or self._events is None:  # closed or dropped: buffer anew
            self._events = session.EventsHeld()
        iterator = self._next_events(self._events)
        self._consumer = weakref.ref(iterator)
        return iterator

    async def _next_events(self, events: session.EventsHeld) -> AsyncGenerator[EventValue]:
        try:
            while True:
                while not events:
                    await self._connection()
                    if not events:  # else pushed while a reconnect() was waited for
                        self._wake.clear()
                        await self._wake.wait()
                value = events.take()
                if isinstance(value, errors.TradingError):
                    raise value
                yield value
        except GeneratorExit:  # closed, not ended by an error: events() again buffers anew
            if self._events is events:  # else events() has since buffered anew
                self._events = None
            raise
        except BaseException:  # an error, or a cancelled anext(): events() again keeps those held
            self._consumer = None  # only the current consumer can still run
            raise

    def _push(self, value: _Held) -> None:
        if self._events is not None:  # else events() not called yet
            self._events.push(value, self.events_buffer)

    async def _connection(self) -> int:
        """The current connection's number, once a reconnect() in progress has returned; raises
        ConnectionClosed if there is none."""
        if self._opener not in (None, asyncio.current_task()):
            await asyncio.wait({self._opener})
        if self._closed:
            raise errors.ConnectionClosed("not connected")
        return self._opened

    async def _order(self, body: Message) -> Order:
        order = (await self._call(self._session.new_request(body))).order
        if order is None:  # the Session gives every OrderResult without an error an order
            raise RuntimeError("order reply without an order")
        return order

    async def _call(self, request: tuple[int, bytes]) -> ReplyReady:
        cid, frame = request
        if self._closed or self._opener not in (None, asyncio.current_task()):
            self._session.fail(cid)
            raise errors.ConnectionClosed("not connected; the request was not sent")
        future: asyncio.Future[ReplyReady] = asyncio.get_running_loop().create_future()
        self._waiting[cid] = future
        sent = False
        try:
            with contextlib.suppress(TimeoutError):
                async with asyncio.timeout(self.timeout):
                    with contextlib.suppress(OSError):  # as in _read; the read task fails future
                        async with self._send_lock:  # so a resumed writer pauses the next one
                            await self._writer.drain()  # an engine not reading: wait, time out
                            if not self._closed and not future.done():  # else connection lost
                                self._writer.write(frame)
                                sent = True
                    await asyncio.wait({future})  # a reply racing the timeout is still read below
        finally:
            del self._waiting[cid]
            lost = self._session.fail(cid)  # not None: no reply yet (timed out or cancelled)
            if future.done() and not future.cancelled():
                future.exception()  # retrieved, should this caller have been cancelled
        failed = lost or future.exception()  # None: a reply came, else connection lost
        if isinstance(failed, errors.ConnectionClosed) and not sent:
            raise errors.ConnectionClosed("no reply; the request was not sent")
        if failed is not None:
            raise failed
        reply = future.result()
        if reply.error is not None:
            raise reply.error
        return reply

    async def _read(self, reader: asyncio.StreamReader) -> None:
        frames = FrameBuffer()
        try:
            while data := await reader.read(65536):
                for payload in frames.feed(data):
                    self._dispatch(payload)
        except WireError as error:  # the engine broke the protocol: drop the connection
            with contextlib.suppress(WireError):
                for payload in error.frames:
                    self._dispatch(payload)
        except OSError:
            pass
        finally:
            self._closed = True
            self._writer.transport.abort()  # close() would keep callers waiting in drain()
            for cid, lost in self._session.fail_all_pending().items():
                self._waiting[cid].set_exception(lost)
            self._push(errors.ConnectionClosed("connection closed"))
            self._wake.set()

    def _dispatch(self, payload: bytes) -> None:
        """Hands a reply to its caller, and an event to events(); a tick wakes wait_for_update()."""
        reply = self._session.on_frame(payload)
        if isinstance(reply, ReplyReady):
            future = self._waiting.get(reply.correlation_id)
            if future is not None and not future.done():
                future.set_result(reply)
        elif reply is not None:
            if isinstance(reply.value, Tick):
                self._updated.add(reply.value.instrument)
            self._wake.set()
            self._push(reply.value)
