"""Regression checks for watchdog/reset detection in the hardware soak harness."""

import importlib.util
import queue
import sys
import threading
import types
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

    def write(self, data):
        if data == b"T:RX\n":
            self.rx_writes += 1
            if self.tdeck.rx_script is not None:
                total, lines = self.tdeck.rx_script
            elif self.tdeck.probe_finished:
                total, lines = 1, ["T:RXMSG src=peer content=echo: ok"]
            else:
                total = 1
                lines = ["T:RXMSG src=peer content=BZ2OK:" + "x" * 900]
            self.tdeck._line_q.put(f"T:OK count={total}")
            for line in lines:
                self.tdeck._line_q.put(line)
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
        return "Message RX: from=pyxis_dest BZ2PROBE Echo SENT"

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
