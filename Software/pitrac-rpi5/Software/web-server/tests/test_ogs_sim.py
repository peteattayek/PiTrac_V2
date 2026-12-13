import asyncio
import json
from unittest.mock import MagicMock

import pytest

from models import ShotData
from sims.ogs_sim import OGSSim, build_shot_payload


def test_build_shot_payload_maps_and_clamps():
    shot = ShotData(speed=101.2, launch_angle=15.4, side_angle=-2.1,
                     back_spin=3000, side_spin=-300)
    p = build_shot_payload(shot)
    assert p["type"] == "shot"
    assert p["unit"] == "imperial"
    s = p["shot"]
    assert s["ballSpeed"] == 101.2
    assert s["verticalLaunchAngle"] == 15.4
    assert s["horizontalLaunchAngle"] == -2.1
    # total spin magnitude and a negative (left) axis for negative side spin
    assert s["spinSpeed"] == pytest.approx(3015, abs=1)
    assert s["spinAxis"] < 0


def test_build_shot_payload_clamps_out_of_range():
    shot = ShotData(speed=200, launch_angle=80, side_angle=-90,
                    back_spin=0, side_spin=9000)
    s = build_shot_payload(shot)["shot"]
    assert s["verticalLaunchAngle"] == 45
    assert s["horizontalLaunchAngle"] == -45
    assert -45 <= s["spinAxis"] <= 45


@pytest.mark.asyncio
async def test_stereo_shot_out_of_ogs_range_is_withheld_without_clamping():
    fake = _FakeOGS()
    await fake.start()
    sim = OGSSim(host="127.0.0.1", port=fake.port, keepalive_sec=999)
    await sim.connect()

    shot = ShotData(
        speed=110.0,
        launch_angle=60.0,
        side_angle=0.0,
        back_spin=2500,
        side_spin=0,
        reconstruction_mode="STEREO",
    )
    ok, reason = sim.validate_shot(shot)
    assert ok is False
    assert "launch_angle" in reason
    outcome = await sim.send_shot(shot)
    assert outcome.status == "not_sent"
    await asyncio.sleep(0.05)
    await sim.disconnect()
    await fake.stop()

    assert [m for m in fake.messages if m.get("type") == "shot"] == []


class _FakeOGS:
    """Minimal asyncio TCP server that records newline-delimited JSON it receives."""
    def __init__(self):
        self.messages = []
        self.connection_count = 0
        self._server = None
        self.port = None

    async def start(self):
        self._server = await asyncio.start_server(self._handle, "127.0.0.1", 0)
        self.port = self._server.sockets[0].getsockname()[1]

    async def _handle(self, reader, writer):
        self.connection_count += 1
        while True:
            line = await reader.readline()
            if not line:
                break
            self.messages.append(json.loads(line))
        writer.close()

    async def stop(self):
        self._server.close()
        await self._server.wait_closed()


@pytest.fixture(autouse=True)
def _enable_sockets_if_plugin_present():
    try:
        import pytest_socket
        pytest_socket.enable_socket()
    except ImportError:
        pass


@pytest.mark.asyncio
async def test_connect_sends_ready_then_shot():
    fake = _FakeOGS()
    await fake.start()
    sim = OGSSim(host="127.0.0.1", port=fake.port, keepalive_sec=999)
    await sim.connect()
    await sim.send_shot(ShotData(speed=99.0, launch_angle=12.0, side_angle=1.0,
                                 back_spin=2500, side_spin=200))
    await asyncio.sleep(0.05)
    await sim.disconnect()
    await fake.stop()

    assert sim.status == "off"
    types = [m["type"] for m in fake.messages]
    assert types[0] == "device" and fake.messages[0]["status"] == "busy"
    assert "shot" in types


@pytest.mark.asyncio
async def test_double_connect_does_not_leak():
    fake = _FakeOGS()
    await fake.start()
    sim = OGSSim(host="127.0.0.1", port=fake.port, keepalive_sec=999)
    await sim.connect()
    first_task = sim._keepalive_task
    await sim.connect()  # second connect must be a no-op
    await asyncio.sleep(0.05)
    assert sim._keepalive_task is first_task      # keepalive task not replaced
    assert fake.connection_count == 1             # only one socket opened
    await sim.disconnect()
    await fake.stop()


@pytest.mark.asyncio
async def test_connect_failure_sets_error_status():
    # Nothing listening on this port.
    sim = OGSSim(host="127.0.0.1", port=1, keepalive_sec=999)
    await sim.connect()
    await asyncio.sleep(0.05)
    assert sim.status in ("error", "connecting")
    await sim.disconnect()


@pytest.mark.asyncio
async def test_connect_timeout_is_a_connect_failure(monkeypatch):
    async def never_connects(host, port):
        await asyncio.Event().wait()

    monkeypatch.setattr(asyncio, "open_connection", never_connects)
    sim = OGSSim(host="10.255.255.1", port=3111, keepalive_sec=999)
    sim.CONNECT_TIMEOUT_SEC = 0.05

    await asyncio.wait_for(sim.connect(), 1)

    assert sim.status == "error"
    assert sim.info()["detail"] == "no answer within 0.05 seconds"
    assert sim._writer is None
    assert sim._reconnect_task is not None
    await sim.disconnect()


@pytest.mark.asyncio
async def test_cancel_during_first_send_closes_socket(monkeypatch):
    async def stalled_drain():
        await asyncio.Event().wait()

    writer = MagicMock()
    writer.drain = stalled_drain

    async def opens(host, port):
        return MagicMock(), writer

    monkeypatch.setattr(asyncio, "open_connection", opens)
    sim = OGSSim(host="127.0.0.1", port=3111, keepalive_sec=999)
    task = asyncio.create_task(sim.connect())
    while not writer.write.called:
        await asyncio.sleep(0)

    task.cancel()
    with pytest.raises(asyncio.CancelledError):
        await task

    writer.close.assert_called_once()
    assert sim._writer is None
    assert sim.status == "off"


@pytest.mark.asyncio
async def test_disconnect_during_connect_closes_the_late_socket(monkeypatch):
    opened = asyncio.Event()
    writer = MagicMock()

    async def slow_open(host, port):
        await opened.wait()
        return MagicMock(), writer

    monkeypatch.setattr(asyncio, "open_connection", slow_open)
    sim = OGSSim(host="127.0.0.1", port=3111, keepalive_sec=999)
    task = asyncio.create_task(sim.connect())
    for _ in range(5):
        await asyncio.sleep(0)
    await sim.disconnect()
    opened.set()
    await task

    writer.close.assert_called_once()
    writer.write.assert_not_called()
    assert sim._writer is None
    assert sim.status == "off"


@pytest.mark.asyncio
async def test_failed_connect_after_disconnect_leaves_status_off(monkeypatch):
    refused = asyncio.Event()

    async def slow_refusal(host, port):
        await refused.wait()
        raise ConnectionRefusedError("refused")

    monkeypatch.setattr(asyncio, "open_connection", slow_refusal)
    sim = OGSSim(host="127.0.0.1", port=3111, keepalive_sec=999)
    task = asyncio.create_task(sim.connect())
    for _ in range(5):
        await asyncio.sleep(0)
    await sim.disconnect()
    refused.set()
    await task

    assert sim.status == "off"
    assert sim._reconnect_task is None


@pytest.mark.asyncio
async def test_disconnect_does_not_wait_forever_for_the_socket_to_close():
    async def never_closes():
        await asyncio.Event().wait()

    writer = MagicMock()
    writer.wait_closed = never_closes
    sim = OGSSim(host="127.0.0.1", port=3111, keepalive_sec=999)
    sim.DISCONNECT_TIMEOUT_SEC = 0.05
    sim._writer = writer

    await asyncio.wait_for(sim.disconnect(), 1)

    writer.transport.abort.assert_called_once()
    assert sim.status == "off"


@pytest.mark.asyncio
async def test_device_status_follows_the_ball():
    fake = _FakeOGS()
    await fake.start()
    sim = OGSSim(host="127.0.0.1", port=fake.port, keepalive_sec=999)
    await sim.connect()
    await sim.on_ball_state(True)
    await sim.on_ball_state(False)
    await asyncio.sleep(0.05)
    await sim.disconnect()
    await fake.stop()

    assert [m["status"] for m in fake.messages] == ["busy", "ready", "busy"]


@pytest.mark.asyncio
async def test_back_to_back_messages_arrive_in_separate_reads():
    reads = []

    async def handle(reader, writer):
        while chunk := await reader.read(4096):
            reads.append(chunk)
        writer.close()

    server = await asyncio.start_server(handle, "127.0.0.1", 0)
    sim = OGSSim(host="127.0.0.1", port=server.sockets[0].getsockname()[1], keepalive_sec=999)
    await sim.connect()
    await sim.send_shot(ShotData(speed=99.0, launch_angle=12.0, side_angle=1.0, back_spin=2500, side_spin=200))
    await sim.on_ball_state(False)
    await asyncio.sleep(0.05)
    await sim.disconnect()
    server.close()
    await server.wait_closed()

    # OGS JSON.parses each read on its own
    assert [json.loads(r)["type"] for r in reads] == ["device", "shot", "device"]


@pytest.mark.asyncio
async def test_player_updates_log_the_club(caplog):
    async def handle(reader, writer):
        writer.write(b'{"type": "player", "data": {"club": {"id": "PT", "name": "Putter"}}}\n')
        await writer.drain()
        await reader.read()
        writer.close()

    server = await asyncio.start_server(handle, "127.0.0.1", 0)
    sim = OGSSim(host="127.0.0.1", port=server.sockets[0].getsockname()[1], keepalive_sec=999)
    with caplog.at_level("INFO", logger="sims.ogs_sim"):
        await sim.connect()
        await asyncio.sleep(0.05)
        await sim.disconnect()
    server.close()
    await server.wait_closed()

    assert "OGS player update" in caplog.text and "PT" in caplog.text


@pytest.mark.asyncio
async def test_result_is_reported_once_for_the_last_shot():
    results = []

    async def handle(reader, writer):
        await reader.readline()
        await reader.readline()
        result = {"type": "result", "data": {"result": {"carry": 196.07, "total": 202.55}, "club": {"id": "DR"}}}
        for _ in range(2):
            writer.write((json.dumps(result) + "\n").encode())
            await writer.drain()
            await asyncio.sleep(0.02)
        await reader.read()
        writer.close()

    async def on_result(shot_id, data):
        results.append((shot_id, data["result"]["carry"]))

    server = await asyncio.start_server(handle, "127.0.0.1", 0)
    sim = OGSSim(host="127.0.0.1", port=server.sockets[0].getsockname()[1], keepalive_sec=999, on_result=on_result)
    await sim.connect()
    shot = ShotData(speed=99.0, launch_angle=12.0, side_angle=1.0, back_spin=2500, side_spin=200)
    shot.shot_id = 1717236000123
    await sim.send_shot(shot)
    await asyncio.sleep(0.1)
    await sim.disconnect()
    server.close()
    await server.wait_closed()

    assert results == [(1717236000123, 196.07)]


@pytest.mark.asyncio
async def test_overlapping_shots_and_untagged_duplicates_never_steal_a_result():
    from unittest.mock import AsyncMock

    record = AsyncMock()
    sim = OGSSim("localhost", on_result=record)
    sim._writer = MagicMock()
    sim._send_or_reconnect = AsyncMock()
    a = ShotData(speed=99, shot_id=1, event_key="A")
    b = ShotData(speed=101, shot_id=2, event_key="B")
    async def reply(**extra):
        await sim._on_message({"type": "result", "data": {"result": {"carry": 123.4}, **extra}})
    assert (await sim.send_shot(a)).status == "sent"
    assert (await sim.send_shot(b)).status == "sent"
    await reply()
    await reply(shot={"ballSpeed": 99})  # Partial echo cannot identify A.
    record.assert_not_awaited()
    for shot in (b, a, a):
        await reply(shot=build_shot_payload(shot)["shot"])
    assert [(c.args[0], c.kwargs["event_key"]) for c in record.await_args_list] == [(2, "B"), (1, "A")]
    # Repeating A's on-wire metrics cannot reopen the consumed slot for a duplicate.
    assert (await sim.send_shot(ShotData(speed=99, shot_id=3, event_key="C"))).status == "sent"
    await reply(shot=build_shot_payload(a)["shot"])
    await reply()
    assert record.await_count == 2

    sim._teardown_socket()
    sim._writer = MagicMock()
    await reply(shot=build_shot_payload(b)["shot"])
    assert record.await_count == 2
    async def early_reply(payload):
        await reply(shot=payload["shot"])
    sim._send_or_reconnect = early_reply
    assert (await sim.send_shot(b)).status == "sent"
    assert record.await_count == 3 and record.await_args.kwargs["event_key"] == "B"


@pytest.mark.asyncio
async def test_ogs_post_sleep_pre_send_check_withholds_zero_bytes():
    from sim_interface import SEND_NOT_SENT, SEND_SENT

    fake = _FakeOGS()
    await fake.start()
    sim = OGSSim(host="127.0.0.1", port=fake.port, keepalive_sec=999)
    await sim.connect()
    try:
        first = ShotData(speed=99.0, launch_angle=12.0, side_angle=1.0, back_spin=2500, side_spin=200, shot_id=10, event_key="ogs-1")
        out1 = await sim.send_shot(first, pre_send_check=lambda _s: (True, ""))
        assert out1.status == SEND_SENT

        # Second shot hits the 100 ms _MIN_SEND_GAP_SEC sleep; flip the check to expired during that sleep.
        allowed = [True]

        async def _expire_during_gap():
            await asyncio.sleep(0.02)
            allowed[0] = False

        second = ShotData(speed=103.0, launch_angle=13.0, side_angle=0.5, back_spin=2700, side_spin=-50, shot_id=11, event_key="ogs-2")
        expirer = asyncio.create_task(_expire_during_gap())
        out2 = await sim.send_shot(second, pre_send_check=lambda _s: (allowed[0], "STALE_FOR_SIM" if not allowed[0] else ""))
        await expirer
        await asyncio.sleep(0.03)

        assert out2.status == SEND_NOT_SENT
        assert out2.detail == "STALE_FOR_SIM"
        assert sim.status == "connected"
        sent_shots = [m for m in fake.messages if m.get("type") == "shot"]
        assert len(sent_shots) == 1
        assert sent_shots[0]["shot"]["ballSpeed"] == 99.0
        assert len(sim._result_slots) == 1
    finally:
        await sim.disconnect()
        await fake.stop()
