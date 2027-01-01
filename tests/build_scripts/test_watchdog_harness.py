"""Regression checks for watchdog/reset detection in the hardware soak harness."""

import importlib.util
import queue
import sys
import threading
import types
import zlib
from pathlib import Path
from unittest.mock import patch


REPO_ROOT = Path(__file__).resolve().parents[2]
HARNESS_PATH = REPO_ROOT / "tests/hardware/tdeck_harness.py"
SPEC = importlib.util.spec_from_file_location("tdeck_harness", HARNESS_PATH)
assert SPEC is not None
HARNESS = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
with patch.dict(sys.modules, {"serial": types.ModuleType("serial")}):
    SPEC.loader.exec_module(HARNESS)


RX_PREFIX_BYTES = 32


def make_rx_line(content=b"echo: ok", *, sequence=1, epoch=1, req=1,
                 crc32=None, stages="callback_entry,received,saved,rendered",
                 byte_length=None, prefix_bytes=None, truncated=None,
                 include_content=True, omit_fields=(), stage_memory=None):
    if isinstance(content, str):
        content = content.encode("ascii")
    length = len(content) if byte_length is None else byte_length
    prefix = content[:RX_PREFIX_BYTES] if prefix_bytes is None else prefix_bytes
    if crc32 is None:
        crc32 = zlib.crc32(content)
    if truncated is None:
        truncated = length > RX_PREFIX_BYTES
    tokens = [
        f"req={req}", f"epoch={epoch}", f"seq={sequence}",
        f"bytes={length}", f"crc={crc32:08x}", f"prefix={prefix.hex()}",
        f"truncated={int(truncated)}", f"stages={stages}",
        "callback_ms=1", "save_ms=2", "ui_ms=3", "ram_free=1000",
        "ram_largest=500", "psram_free=2000", "psram_largest=1000",
        "stack_bytes=256", "lvgl_stack_bytes=512", "loop=7",
    ]
    if stage_memory is not None:
        tokens.append(f"stage_memory={stage_memory}")
    tokens = [token for token in tokens
              if token.split("=", 1)[0] not in omit_fields]
    line = "T:RXMSG src=peer"
    if include_content and not truncated:
        line += " content=" + content.decode("ascii")
    return line + " " + " ".join(tokens)


def rx_header(count, *, epoch=1, req=1):
    return f"T:OK count={count} epoch={epoch} req={req} boot_reset=0 boot_step=0"


def test_fault_classifier_detects_watchdog_panic_and_reboot_evidence():
    assert HARNESS.is_fault_line("Guru Meditation Error: Core 0 panic'ed")
    assert HARNESS.is_fault_line("Reset reason: TASK_WDT (6)")
    assert HARNESS.is_fault_line("rst:0xc (SW_CPU_RESET)")
    assert not HARNESS.is_fault_line("Task Watchdog: loopTask subscribed")
    assert not HARNESS.is_fault_line("normal message traffic")


def test_fault_queue_is_armed_atomically_after_intentional_boot():
    tdeck = HARNESS.TDeck.__new__(HARNESS.TDeck)
    tdeck._fault_q = queue.Queue()
    tdeck._fault_lock = threading.Lock()
    tdeck._fault_monitor_armed = threading.Event()

    # Evidence from the intentional harness reset is ignored while unarmed.
    tdeck._record_fault_if_armed("Reset reason: SOFTWARE")
    assert tdeck.drain_faults() == []

    # arm_fault_monitor holds the same lock used by the reader-side recorder, so
    # no reset line can land in the gap between clearing boot evidence and arming.
    tdeck.arm_fault_monitor()
    assert tdeck._fault_monitor_armed.is_set()
    tdeck._record_fault_if_armed("Reset reason: TASK_WDT")
    assert tdeck.drain_faults() == ["Reset reason: TASK_WDT"]
    assert tdeck.drain_faults() == []


class FakeClock:
    def __init__(self):
        self.now = 0.0
        self.on_sleep = None

    def time(self):
        return self.now

    def sleep(self, seconds):
        self.now += max(0.0, seconds)
        if self.on_sleep is not None:
            self.on_sleep(seconds)


class FakeSerial:
    def __init__(self, tdeck):
        self.tdeck = tdeck
        self.rx_writes = 0
        self.rx_requests = []

    def write(self, data):
        if data.startswith(b"T:LOOP"):
            self.rx_writes += 1
            request = data.split()[1].decode("ascii").strip()
            self.tdeck._line_q.put(rx_header(1, req=request))
            self.tdeck._line_q.put(
                f"T:LOOP req={request} epoch=1 seq=1 step=4 elapsed_ms=5 "
                "ram_free=1000 ram_largest=500 psram_free=2000 "
                "psram_largest=1000 stack_bytes=256 lvgl_stack_bytes=512"
            )
            return len(data)
        if data.startswith(b"T:RX"):
            self.rx_writes += 1
            request = data.split()[1] if len(data.split()) > 1 else b"0"
            request = request.decode("ascii").strip()
            self.rx_requests.append(request)
            if isinstance(self.tdeck.rx_script, list):
                script = self.tdeck.rx_script
                if script and isinstance(script[0], list):
                    script = script.pop(0)
                for line in script:
                    self.tdeck._line_q.put(
                        line.replace("{req}", request) if isinstance(line, str) else line
                    )
                return len(data)
            if self.tdeck.rx_script is not None:
                total, lines = self.tdeck.rx_script
            elif self.tdeck.probe_finished:
                body = self.tdeck.last_echo.encode("ascii")
                total, lines = 1, [make_rx_line(body, req=request)]
            else:
                body = b"BZ2OK:" + b"ABCDABCDABCDABCD" * 96
                total = 1
                lines = [make_rx_line(body, req=request)]
            legacy = all(" req=" not in line for line in lines)
            if legacy:
                self.tdeck._line_q.put(f"T:OK count={total}")
            else:
                self.tdeck._line_q.put(rx_header(total, req=request))
            for line in lines:
                self.tdeck._line_q.put(
                    line.replace("{req}", request) if isinstance(line, str) else line
                )
        return len(data)

    def flush(self):
        pass


class FakeTDeck(HARNESS.TDeck):
    def __init__(self, clock, reset_during_probe=False, rx_script=None):
        self.clock = clock
        self.reset_during_probe = reset_during_probe
        self.rx_script = rx_script
        self.ser = FakeSerial(self)
        self._line_q = queue.Queue()
        self._fault_q = queue.Queue()
        self._fault_lock = threading.Lock()
        self._fault_monitor_armed = threading.Event()
        self._stop = threading.Event()
        self.events = []
        self.drained_faults = []
        self.probe_finished = False
        self.closed = False
        self.last_echo = "echo: ok"

    def reset(self):
        self.events.append("reset")

    def arm_fault_monitor(self):
        self.events.append("arm")
        super().arm_fault_monitor()

    def drain_faults(self):
        lines = super().drain_faults()
        self.drained_faults.extend(lines)
        return lines

    def wait_for_line(self, predicate, timeout):
        deadline = self.clock.time() + timeout
        while self.clock.time() < deadline:
            try:
                line = self._line_q.get_nowait()
            except queue.Empty:
                self.clock.sleep(min(0.01, deadline - self.clock.time()))
                continue
            if predicate(line):
                return line
        return None

    def send_command(self, cmd, response_timeout=10.0):
        self.events.append(cmd)
        if cmd == "T:DEST":
            return "T:OK pyxis_dest"
        if cmd.startswith("T:SEND") and "BZ2PROBE" in cmd:
            if self.reset_during_probe:
                self._record_fault_if_armed("Reset reason: TASK_WDT (6)")
            return "T:OK hash=probe state=SENT method=DIRECT"
        if cmd.startswith("T:SEND"):
            self.last_echo = "echo: " + cmd.split(" ", 2)[2]
            return "T:OK hash=message state=SENT method=DIRECT"
        if cmd == "T:RXCLR":
            self.probe_finished = True
            return "T:OK cleared"
        return "T:OK"

    def close(self):
        self.closed = True


class FakeBot:
    def __init__(self):
        self.terminated = False

    def terminate(self):
        self.terminated = True


class FakeFileHandle:
    def close(self):
        pass


def run_main_with_fakes(tmp_path, reset_during_probe=False,
                        panic_during_final_wait=False):
    clock = FakeClock()
    tdeck = FakeTDeck(clock, reset_during_probe=reset_during_probe)
    bot = FakeBot()

    if panic_during_final_wait:
        def inject_panic(_seconds):
            if tdeck.probe_finished:
                clock.on_sleep = None
                tdeck._record_fault_if_armed(
                    "Guru Meditation Error: Core 0 panic'ed"
                )
        clock.on_sleep = inject_panic

    def fake_boot(t, timeout=90):
        t.events.append("boot")
        # This is evidence from the intentional reset, not a soak failure.
        t._record_fault_if_armed("Reset reason: SOFTWARE")
        return True

    def fake_start_echobot(peer_hex=""):
        Path(HARNESS.ECHOBOT_LOG).write_text(
            "Delivery dest hash=bot_dest.\n"
            "Path to peer pyxis_dest known via cached announce\n"
        )
        return bot, FakeFileHandle()

    def fake_echobot_log_after(marker, predicate, timeout=30):
        return ("Message RX: from=pyxis_dest BZ2PROBE Echo SENT "
                "Echo resource compression=bz2")

    with patch.object(HARNESS, "TDeck", lambda: tdeck), \
            patch.object(HARNESS, "time", clock), \
            patch.object(HARNESS, "HARNESS_LOG", str(tmp_path / "harness.log")), \
            patch.object(HARNESS, "ECHOBOT_LOG", str(tmp_path / "echobot.log")), \
            patch.object(HARNESS, "TDECK_LOG", str(tmp_path / "tdeck.log")), \
            patch.object(HARNESS, "start_echobot", fake_start_echobot), \
            patch.object(HARNESS, "wait_for_pyxis_boot", fake_boot), \
            patch.object(HARNESS, "wait_for_tcp_link", lambda *a, **k: True), \
            patch.object(HARNESS, "wait_for_path", lambda *a, **k: True), \
            patch.object(HARNESS, "echobot_announce_dest",
                         lambda *a, **k: "bot_dest"), \
            patch.object(HARNESS, "echobot_log_after", fake_echobot_log_after), \
            patch.dict(HARNESS.os.environ, {"PYXIS_PROPAGATION_NODE_HEX": ""}), \
            patch.object(sys, "argv",
                         ["tdeck_harness.py", "--cadence", "0.01"]):
        try:
            result = HARNESS.main()
        finally:
            if HARNESS._log_fh is not None:
                HARNESS._log_fh.close()
                HARNESS._log_fh = None
    return result, tdeck, clock


def probe_command_index(tdeck):
    return next(i for i, event in enumerate(tdeck.events)
                if event.startswith("T:SEND") and "BZ2PROBE" in event)


def test_main_arms_before_probe_and_fails_reset_during_probe(tmp_path):
    result, tdeck, _clock = run_main_with_fakes(
        tmp_path, reset_during_probe=True
    )

    assert result != 0
    assert tdeck.events.count("arm") == 1
    assert tdeck.events.index("arm") < probe_command_index(tdeck)
    assert "Reset reason: TASK_WDT (6)" in tdeck.drained_faults


def test_main_detects_panic_during_final_observation(tmp_path):
    result, tdeck, _clock = run_main_with_fakes(
        tmp_path, panic_during_final_wait=True
    )

    assert result != 0
    assert any("Guru Meditation Error" in line
               for line in tdeck.drained_faults)


def test_main_intentional_boot_reset_is_clean_pass(tmp_path):
    result, tdeck, _clock = run_main_with_fakes(tmp_path)

    assert result == 0
    assert tdeck.events.count("arm") == 1
    assert tdeck.events.index("arm") < probe_command_index(tdeck)
    assert tdeck.drained_faults == []


def test_poll_tdeck_rx_bounds_overflow_dump_by_emitted_entries():
    clock = FakeClock()
    lines = [f"T:RXMSG src=peer content=echo: {i}" for i in range(32)]
    tdeck = FakeTDeck(clock, rx_script=(33, lines))

    with patch.object(HARNESS, "time", clock):
        result = HARNESS.poll_tdeck_rx(tdeck, "echo: 31", timeout=0.05)

    assert result == lines[-1]
    assert clock.now < 0.05
    assert tdeck.ser.rx_writes == 1


def test_rx_record_parser_checks_short_checksum_and_bounded_prefix():
    body = b"echo: ok"
    record = HARNESS.parse_rx_record(
        make_rx_line(body, sequence=7, epoch=3, req=9)
    )

    assert record is not None
    assert record["sequence"] == 7
    assert record["epoch"] == 3
    assert record["request"] == 9
    assert record["byte_length"] == len(body)
    assert record["crc32"] == zlib.crc32(body)
    assert record["prefix"] == body
    assert HARNESS.rx_record_matches(
        record, "echo: ok", expected_length=len(body),
        expected_crc32=zlib.crc32(body), expected_prefix=body,
    )
    assert HARNESS.rx_record_durable(record)


def test_rx_record_parser_preserves_per_stage_memory_samples():
    stage_memory = (
        "callback_entry:1000,500,2000,1000,256,512;"
        "save_begin:900,450,1900,950,250,500;"
        "rendered:800,400,1800,900,240,480"
    )
    record = HARNESS.parse_rx_record(make_rx_line(
        b"echo: ok", stage_memory=stage_memory
    ))

    assert record is not None
    assert record["stage_memory"]["callback_entry"]["ram_free"] == 1000
    assert record["stage_memory"]["save_begin"]["ram_free"] == 900
    assert record["stage_memory"]["rendered"]["ram_free"] == 800
    assert record["stage_memory"]["rendered"]["lvgl_stack_bytes"] == 480


def test_receive_records_retain_memory_by_stage_identifier():
    source = (REPO_ROOT / "src/main.cpp").read_text()
    assert "TestMemorySample stage_memory[TEST_RX_STAGE_COUNT];" in source
    assert "entry->stage_memory[stage] = test_memory_sample();" in source
    assert "stage_memory=" in source


def test_sent_state_tracks_router_delivery_outcomes():
    source = (REPO_ROOT / "src/main.cpp").read_text()
    delivered = source.split("router->register_delivered_callback(", 1)[1].split(
        "router->register_failed_callback(", 1
    )[0]
    failed = source.split("router->register_failed_callback(", 1)[1].split(
        "// Boot profiling complete", 1
    )[0]

    delivered_update = (
        "test_sent_state_update(msg_hash, LXMF::Type::Message::DELIVERED);"
    )
    failed_update = "test_sent_state_update(msg_hash, LXMF::Type::Message::FAILED);"
    assert delivered.index(delivered_update) < delivered.index(
        "if (!message_store) return;"
    )
    assert failed.index(failed_update) < failed.index("if (!message_store) return;")
    assert "entry->state = state;" in source


def test_rx_record_parser_rejects_wrong_checksum_and_truncated_lines():
    body = b"echo: ok"
    wrong_crc = zlib.crc32(body) ^ 1
    assert HARNESS.parse_rx_record(
        make_rx_line(body, crc32=wrong_crc)
    ) is None
    assert HARNESS.parse_rx_record(
        make_rx_line(body, omit_fields={"crc"})
    ) is None
    assert HARNESS.parse_rx_record(
        make_rx_line(body, prefix_bytes=body[:-1])
    ) is None


def test_rx_poll_handles_wrap_and_stale_replies():
    clock = FakeClock()
    lines = [
        rx_header(1, epoch=9, req=999),
        make_rx_line(b"echo: stale", epoch=9, req=999),
        rx_header(33, epoch=2, req="{req}"),
    ]
    lines.extend(
        make_rx_line(f"echo: {index}".encode("ascii"), sequence=index + 2,
                     epoch=2, req="{req}")
        for index in range(32)
    )
    tdeck = FakeTDeck(clock, rx_script=lines)

    with patch.object(HARNESS, "time", clock):
        result = HARNESS.poll_tdeck_rx(tdeck, "echo: 31", timeout=0.05)

    assert result is not None
    record = HARNESS.parse_rx_record(result)
    assert record["sequence"] == 33
    assert record["epoch"] == 2
    assert clock.now < 0.05
    assert tdeck.ser.rx_writes == 1


def test_rx_poll_retries_a_late_echo_with_a_fresh_request():
    clock = FakeClock()
    tdeck = FakeTDeck(clock, rx_script=[
        [rx_header(0, epoch=2, req="{req}")],
        [rx_header(1, epoch=2, req="{req}"),
         make_rx_line(b"echo: late", epoch=2, req="{req}")],
    ])
    with patch.object(HARNESS, "time", clock):
        result = HARNESS.poll_tdeck_rx(tdeck, "echo: late", timeout=3.0)

    assert result is not None
    assert HARNESS.parse_rx_record(result)["content"] == "echo: late"
    assert tdeck.ser.rx_writes == 2
    assert len(set(tdeck.ser.rx_requests)) == 2


def test_rx_poll_ignores_stale_record_after_current_header():
    clock = FakeClock()
    tdeck = FakeTDeck(clock, rx_script=[
        rx_header(1, epoch=2, req="{req}"),
        make_rx_line(b"echo: stale", epoch=1, req=999),
        make_rx_line(b"echo: ok", epoch=2, req="{req}"),
    ])
    with patch.object(HARNESS, "time", clock):
        result = HARNESS.poll_tdeck_rx(tdeck, "echo: ok", timeout=0.05)

    assert result is not None
    assert HARNESS.parse_rx_record(result)["epoch"] == 2
    assert tdeck.ser.rx_writes == 1


def test_rx_poll_rejects_wrong_checksum_and_clear_stale_epoch():
    clock = FakeClock()
    body = b"echo: ok"
    wrong = make_rx_line(body, epoch=2, req="{req}",
                         crc32=zlib.crc32(body) ^ 1)
    tdeck = FakeTDeck(clock, rx_script=[
        rx_header(1, epoch=2, req="{req}"), wrong,
    ])
    with patch.object(HARNESS, "time", clock):
        assert HARNESS.poll_tdeck_rx(tdeck, "echo: ok", timeout=0.05) is None

    clock = FakeClock()
    tdeck = FakeTDeck(clock, rx_script=[
        make_rx_line(b"echo: stale", epoch=1, req=999),
        rx_header(0, epoch=2, req="{req}"),
    ])
    with patch.object(HARNESS, "time", clock):
        assert HARNESS.poll_tdeck_rx(tdeck, "echo: stale", timeout=0.05) is None


def test_receipt_with_save_failure_is_not_durable_success():
    failed = HARNESS.parse_rx_record(make_rx_line(
        stages="callback_entry,received,save_begin,save_end,save_failed"
    ))
    telemetry = HARNESS.parse_rx_record(make_rx_line(
        stages="callback_entry,received,telemetry_only"
    ))
    saved = HARNESS.parse_rx_record(make_rx_line(
        stages="callback_entry,received,save_begin,save_end,saved,rendered"
    ))

    assert failed is not None and not HARNESS.rx_record_durable(failed)
    assert telemetry is not None and not HARNESS.rx_record_durable(telemetry)
    assert saved is not None and HARNESS.rx_record_durable(saved)


def test_loop_record_parser_preserves_raw_byte_units():
    record = HARNESS.parse_loop_record(
        "T:LOOP req=4 epoch=2 seq=9 step=7 elapsed_ms=11 ram_free=1000 "
        "ram_largest=500 psram_free=2000 psram_largest=1000 "
        "stack_bytes=256 lvgl_stack_bytes=512"
    )
    assert record is not None
    assert record["request"] == 4
    assert record["epoch"] == 2
    assert record["loop_step"] == 7
    assert record["elapsed_ms"] == 11
    assert record["stack_bytes"] == 256
    assert record["lvgl_stack_bytes"] == 512
    assert HARNESS.parse_loop_record("T:LOOP req=4 epoch=2") is None


def test_send_command_discards_stale_terminal_replies():
    tdeck = HARNESS.TDeck.__new__(HARNESS.TDeck)
    tdeck._line_q = queue.Queue()
    tdeck._line_q.put("T:OK stale")

    class Serial:
        def write(self, _data):
            tdeck._line_q.put("T:OK fresh")

        def flush(self):
            pass

    tdeck.ser = Serial()
    assert tdeck.send_command("T:DEST", response_timeout=0.1) == "T:OK fresh"
    assert tdeck._line_q.empty()
