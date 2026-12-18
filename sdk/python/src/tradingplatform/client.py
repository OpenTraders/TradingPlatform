"""Blocking strategy client: Unix-socket I/O around the sans-IO Session; no background threads."""

import contextlib
import dataclasses
import inspect
import math
import select
import socket
import time
import weakref
from collections.abc import Callable, Generator, Iterable
from decimal import Decimal

from google.protobuf.message import Message

from tradingplatform import errors, session, values
from tradingplatform._proto.tp.v1 import bus_pb2
from tradingplatform.aio import DEFAULT_TIMEOUT, EVENTS_BUFFER, EventValue, _Held, _setting
from tradingplatform.session import FrameBuffer, ReplyReady, Session, WireError
from tradingplatform.values import Instrument, Modified, Order, OrderType, Product, Purpose, Side

_DRAIN_BYTES = 4 * 2**20 + 65_536  # engine's outbound cap per connection (ADR-0005) + one recv
_HIGH_WATER = 65_536
"""Bytes not yet taken by the socket above which a request waits to be written, as with
AsyncClient (asyncio's default high-water mark): a wait that times out leaves it unsent."""


class Client:
    """One strategy connection, behaving as AsyncClient (see it): the same methods, arguments,
    errors, timeouts, snapshot sweep and reconnect(), each call returning once its reply has come.
    Use it from one thread at a time. The socket is read only while a call waits, so a connection
    loss is noticed by the next call, and a strategy must make calls often enough to keep reading:
    wait_for_update() and events() read while they wait, and with timeout=0 read what is waiting.
    As with AsyncClient, bus events are held only from the first events() call on."""

    def __init__(self, path: str, strategy_id: str, deployment_id: str, timeout: float) -> None:
        self.timeout = timeout
        self._session = Session()  # kept across reconnects
        self._path, self._ids = path, (strategy_id, deployment_id)
        self._sock: socket.socket | None = None  # None: closed
        self._frames, self._out = FrameBuffer(), bytearray()  # per connection; out: to be written
        self._waiting = 0  # the correlation id waited for
        self._reply: ReplyReady | None = None  # its reply
        self._subscription: dict[Instrument, None] = {}  # subscribed again by reconnect()
        self._updated: set[Instrument] = set()  # ticked, not yet returned by wait_for_update()
        self.events_buffer = EVENTS_BUFFER
        self._events: session.EventsHeld | None = None  # None: events() not called yet
        self._consumer: weakref.ref[Generator[EventValue]] | None = None

    @classmethod
    def connect(
        cls,
        path: str | None = None,
        strategy_id: str | None = None,
        deployment_id: str | None = None,
        timeout: float = DEFAULT_TIMEOUT,
    ) -> Client:
        """As AsyncClient.connect(): a missing argument is read from TP_STRATEGY_SOCKET,
        TP_STRATEGY_ID or TP_DEPLOYMENT_ID (ValueError if not set either)."""
        path = _setting(path, "TP_STRATEGY_SOCKET")
        ids = _setting(strategy_id, "TP_STRATEGY_ID"), _setting(deployment_id, "TP_DEPLOYMENT_ID")
        client = cls(path, *ids, timeout)
        client.reconnect()
        return client

    def reconnect(self) -> values.Snapshot:
        """As AsyncClient.reconnect(): never automatic; closes the connection if open, connects with
        the same arguments, says Hello and returns snapshot(). If this raises, the client is
        closed: reconnect() again. Every instrument subscribe() added is subscribed again, before
        the snapshot; one the engine no longer knows is dropped and reported in unsubscribed."""
        self.close()
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                sock.connect(self._path)  # before self._sock: no connection, no ConnectionClosed
            except BaseException:
                sock.close()
                raise
            self._sock = sock
            self._sock.setblocking(False)
            self._frames, self._out = FrameBuffer(), bytearray()
            self._call(self._session.hello(*self._ids))
            self._updated.intersection_update(self._session.ticks)  # a restart cleared ticks
            unsubscribed = self._subscribe_again()
            snapshot = self.snapshot()
        except BaseException:
            self.close()
            raise
        for instrument in unsubscribed:  # only now: a failed reconnect() reports them
            del self._subscription[instrument]
        self._updated.difference_update(unsubscribed)
        return dataclasses.replace(snapshot, unsubscribed=unsubscribed)

    def close(self) -> None:
        """Closes the connection at once; every call then raises ConnectionClosed, unsent."""
        if self._sock is not None:
            self._sock.close()
            self._sock = None
            self._push(errors.ConnectionClosed("connection closed"))  # each connection's last event

    def __enter__(self) -> Client:
        return self

    def __exit__(self, *exc_info: object) -> None:
        self.close()

    def submit(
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
        """As AsyncClient.submit()."""
        args = request_key, instrument, side, quantity, product, order_type
        return self._order(
            session.submit_order(*args, price=price, trigger_price=trigger_price, purpose=purpose)
        )

    def close_position(
        self,
        request_key: str,
        instrument: Instrument,
        side: Side,
        product: Product,
        quantity: int | None = None,
    ) -> Order:
        """As AsyncClient.close_position()."""
        purpose = Purpose.CLOSE
        return self.submit(request_key, instrument, side, quantity, product, purpose=purpose)

    def modify(
        self,
        engine_order_id: int,
        request_key: str,
        *,
        quantity: int | None = None,
        price: Decimal | None = None,
        trigger_price: Decimal | None = None,
    ) -> Modified:
        """As AsyncClient.modify()."""
        prices = dict(price=price, trigger_price=trigger_price)
        body = session.modify_order(engine_order_id, request_key, quantity=quantity, **prices)
        reply = self._call(self._session.new_request(body))
        if reply.order is None or reply.action is None:  # the Session gives both, else an error
            raise RuntimeError("modify reply without an order and its action")
        return Modified(reply.order, reply.action)

    def cancel(self, engine_order_id: int) -> Order:
        """As AsyncClient.cancel()."""
        return self._order(session.cancel_order(engine_order_id))

    def get_order(self, order: int | str) -> Order:
        """By engine order id (int) or request key (str)."""
        return self._order(session.get_order(order))

    def snapshot(self) -> values.Snapshot:
        """As AsyncClient.snapshot(): refreshes the caches from the engine: its non-final orders and
        positions; cached orders the engine no longer lists are each read again with get_order
        (swept). One the engine does not know (UNKNOWN_ORDER) leaves the caches and is reported in
        unknown, as last cached. Any other failed read raises; every order not yet reported is
        swept again by the next snapshot()."""
        # No engine_instance guard as in AsyncClient: with one thread, a HelloAck (which clears
        # the caches) can only arrive inside reconnect(), never while this sweeps.
        reply = self._call(self._session.new_request(bus_pb2.SnapshotRequest()))
        swept, unknown = list[Order](), list[int]()
        for order_id in reply.stale_orders:
            try:
                swept.append(self.get_order(order_id))
            except errors.NotAccepted as error:
                if error.code is not errors.ErrorCode.UNKNOWN_ORDER:
                    raise
                unknown.append(order_id)  # forgotten only once reported, by the Session
        return self._session.snapshot(reply, swept, unknown)

    def subscribe(self, *instruments: Instrument) -> tuple[Instrument, ...]:
        """As AsyncClient.subscribe(): adds instruments to this connection's tick subscription and
        returns the whole subscription; None, or one the engine does not know, adds nothing."""
        reply = self._call(self._session.new_request(session.subscribe(instruments)))
        subscription = session.subscription_from_proto(reply.envelope.subscribe_result.subscription)
        self._subscription.update(dict.fromkeys(subscription))
        return subscription

    def _subscribe_again(self) -> tuple[Instrument, ...]:
        """As AsyncClient's: the whole subscription, then, if refused, instrument by instrument;
        returns the refused, still subscribed."""
        if not self._subscription or not self._refused(*self._subscription):
            return ()
        return tuple([i for i in list(self._subscription) if self._refused(i)])

    def _refused(self, *instruments: Instrument) -> bool:
        """Subscribes to instruments; True if the engine refuses them as INVALID_ARGUMENT."""
        try:
            self.subscribe(*instruments)
        except errors.NotAccepted as error:
            if error.code is not errors.ErrorCode.INVALID_ARGUMENT:
                raise
            return True
        return False

    def latest_tick(self, instrument: Instrument) -> values.Tick | None:
        """As AsyncClient.latest_tick(): None before any tick; cleared by a restarted engine."""
        return self._session.ticks.get(instrument)

    def wait_for_update(
        self, instruments: Iterable[Instrument] | None = None, timeout: float | None = None
    ) -> frozenset[Instrument]:
        """As AsyncClient.wait_for_update(): the instruments (of those given, else any) ticked
        since it last returned them, waiting up to timeout seconds (None: no limit); empty after
        the timeout. It first reads the input already waiting (up to the engine's 4 MiB cap and
        the client's timeout), so timeout=0 reads without waiting; a wanted tick beats a loss."""
        deadline = time.monotonic() + (math.inf if timeout is None else timeout)
        self._drain(time.monotonic() + self.timeout)  # as a request's; a loss before is noticed
        if self._sock is None:
            raise errors.ConnectionClosed("not connected")
        wanted = None if instruments is None else frozenset(instruments)

        def hit() -> set[Instrument]:
            return self._updated if wanted is None else self._updated & wanted

        self._pump(lambda: bool(hit()), deadline)
        if not (updated := frozenset(hit())) and self._sock is None:
            raise errors.ConnectionClosed("connection lost while waiting for an update")
        self._updated -= updated
        return updated

    def events(self, timeout: float | None = None) -> Generator[EventValue]:
        """As AsyncClient.events(): bus events in order, held from the first call on, across
        reconnects. Raises AlgoStopped when the deployment is stopped (NotAccepted: an engine error
        for no request), and ConnectionClosed after the last event of a connection that was lost,
        closed or reconnected (one unread is held, as is one engine error); call events() again
        after reconnect(). With nothing held, iterating reads the socket until an event comes.
        timeout bounds that: None (as AsyncClient) waits without limit; else, timeout seconds after
        this call it stops reading, and the iterator ends once the events held are yielded. Events
        that come later are held for the next events(), as after AsyncClient's anext() timed out.
        One consumer, as with AsyncClient: RuntimeError while an iterator it returned is unfinished
        and still referenced. Once that iterator is closed (its close(), or a loop that breaks off
        and drops it), events() holds anew from its next call, read as on the first call; one closed
        before its first item counts as closed (held until the next events() discards them). An
        error or the timeout ends it without closing: events() again keeps those held.
        Like wait_for_update(), it first reads the input already waiting (on the first call, before
        it holds events), so timeout=0 reads without waiting. See EVENTS_BUFFER for a consumer that
        falls behind."""
        current = self._consumer() if self._consumer is not None else None
        if current is not None and inspect.getgeneratorstate(current) != inspect.GEN_CLOSED:
            raise RuntimeError("events() already has a consumer")
        if self._consumer is not None:  # closed or dropped before its first item: hold anew
            self._events = None
        deadline = time.monotonic() + (math.inf if timeout is None else timeout)
        self._drain(time.monotonic() + self.timeout)  # as wait_for_update(); a loss is noticed
        if self._events is None:
            self._events = session.EventsHeld()
        iterator = self._consumed(self._events, deadline)
        self._consumer = weakref.ref(iterator)
        return iterator

    def _consumed(self, events: session.EventsHeld, deadline: float) -> Generator[EventValue]:
        try:
            yield from self._next_events(events, deadline)
        except GeneratorExit:  # closed, not ended by an error or the timeout: hold anew
            if self._events is events:  # else events() has since held anew
                self._events = None
            raise
        finally:  # the next events() keeps what is held (unless closed, as just above)
            self._consumer = None

    def _next_events(self, events: session.EventsHeld, deadline: float) -> Generator[EventValue]:
        while True:
            if not events and self._sock is None:
                raise errors.ConnectionClosed("not connected")
            self._pump(lambda: bool(events), deadline)  # a loss pushes its ConnectionClosed
            if not events:  # the deadline passed; events are still held
                return
            value = events.take()
            if isinstance(value, errors.TradingError):
                raise value
            yield value

    def _push(self, value: _Held) -> None:
        if self._events is not None:  # else events() not called yet
            self._events.push(value, self.events_buffer)

    def _order(self, body: Message) -> Order:
        order = self._call(self._session.new_request(body)).order
        if order is None:  # the Session gives every OrderResult without an error an order
            raise RuntimeError("order reply without an order")
        return order

    def _call(self, request: tuple[int, bytes]) -> ReplyReady:
        cid, frame = request
        deadline = time.monotonic() + self.timeout
        try:
            self._drain(deadline)  # so a connection lost before is noticed: unsent
            if self._sock is None:
                raise errors.ConnectionClosed("not connected; the request was not sent")
            self._waiting, self._reply = cid, None
            self._pump(lambda: len(self._out) <= _HIGH_WATER, deadline)  # an engine not reading
            if sent := self._sock is not None and len(self._out) <= _HIGH_WATER:
                self._out += frame
            self._pump(lambda: self._reply is not None, deadline)
        finally:
            self._waiting = 0
            failed, reply = self._session.fail(cid), self._reply  # failed: no reply yet
        if failed is not None or reply is None:  # timed out or connection lost
            if isinstance(failed, errors.ConnectionClosed) and not sent:
                raise errors.ConnectionClosed("no reply; the request was not sent")
            raise failed or errors.ConnectionClosed("no reply")
        if reply.error is not None:
            raise reply.error
        return reply

    def _drain(self, deadline: float) -> None:
        """Reads the input waiting, up to the deadline and _DRAIN_BYTES (a flood never ends)."""
        left = _DRAIN_BYTES
        try:
            while (sock := self._sock) is not None and time.monotonic() < deadline and left > 0:
                left -= len(data := sock.recv(65536))
                self._feed(data)
        except BlockingIOError:
            pass  # nothing more waiting
        except OSError:
            self.close()

    def _pump(self, done: Callable[[], bool], deadline: float) -> None:
        """Writes and reads until done(), the deadline, or connection loss (then closed)."""
        poll = select.poll()
        while (sock := self._sock) is not None and not done():
            if (remaining := deadline - time.monotonic()) <= 0:
                return
            poll.register(sock, select.POLLIN | (select.POLLOUT if self._out else 0))
            flags = sum(flags for _, flags in poll.poll(min(remaining, 3600) * 1000))  # < 2**31 ms
            try:
                if flags & select.POLLOUT:
                    del self._out[: sock.send(self._out)]
                if flags & ~select.POLLOUT:  # readable, hung up or failed: recv says which
                    self._feed(sock.recv(65536))
            except OSError:
                self.close()

    def _feed(self, data: bytes) -> None:
        """Hands a reply to its caller and an event to events(), noting ticks; end of stream, a
        frame that breaks the protocol, or an event events() cannot hold closes the connection."""
        try:
            for payload in self._frames.feed(data):
                self._dispatch(payload)
        except WireError as error:  # the engine broke the protocol: drop the connection
            with contextlib.suppress(WireError):
                for payload in error.frames:
                    self._dispatch(payload)
            data = b""
        if not data:
            self.close()

    def _dispatch(self, payload: bytes) -> None:
        reply = self._session.on_frame(payload)
        if isinstance(reply, ReplyReady):
            if reply.correlation_id == self._waiting:  # else a reply too late, dropped
                self._reply = reply
        elif reply is not None:
            if isinstance(reply.value, values.Tick):
                self._updated.add(reply.value.instrument)
            self._push(reply.value)
