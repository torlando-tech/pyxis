#!/usr/bin/env python3
"""
T-Deck ↔ Mac echo-bot integration harness.

This script drives a pyxis-built T-Deck firmware (with -DPYXIS_TEST_HOOKS)
and a Mac-side LXMF echo bot together, exercising LXMF DIRECT delivery
in both directions over the local rnsd's TCPServerInterface
(host:port configured at firmware-build-time via PYXIS_TEST_TCP_HOST /
PYXIS_TEST_TCP_PORT in platformio.ini).

What it does:

1. Open the T-Deck serial port (/dev/cu.usbmodem1101) and reset the device.
   Stream every line into a captured log; parse `T:OK` / `T:ERR` /
   `T:RXMSG` / `T:PATH` lines for the harness, pass everything else
   through to the log.

2. Wait for pyxis boot: `BOOT END: ui_manager` line, then a TCP
   connect-success log to confirm the rnsd link is up.

3. Start the echo bot AFTER pyxis is fully up (subprocess) so its
   announce arrives while pyxis is listening. Bot uses the same rnsd
   the T-Deck talks to (shared instance via shared_instance_port).

4. Wait for pyxis to learn the bot's path (`T:HASPATH <bot_dest>`
   returns `T:OK 1`), with bot manually re-announcing if needed.

5. Test loop, repeating until either a failure or the soak deadline:
   - Send short message from pyxis to bot via `T:SEND`.
   - Wait for bot to log RX + ECHO SENT.
   - Wait for pyxis to log RX (poll `T:RX`).
   - Verify the bounded echo prefix/length/CRC and durable stage.
   - Send long (~1KB) message and repeat.
   - Sleep `--cadence` seconds between rounds.

6. Soak: pass `--soak-hours 1.0` for the watchdog acceptance run. The
   default is one pass. Any crash or reset after initialization is a failure.

Usage:
    # Run with a python that has pyserial available. PlatformIO's
    # bundled python works:
    python3 tests/hardware/tdeck_harness.py --soak-hours 1.0 --cadence 30

Outputs:
    /tmp/tdeck-harness.log         — combined timestamped event log
    /tmp/tdeck-harness-tdeck.log   — verbatim serial output from T-Deck
    /tmp/echobot.log               — echo bot's own log (subprocess stdout)

Exits 0 on full success, 1 on failure.
"""
import os, sys, time, threading, subprocess, argparse, queue, signal
import datetime
import zlib

# pyserial: try the active python first, fall back to PlatformIO's
# bundled site-packages if the user runs us through system python.
try:
    import serial  # noqa: F401
except ImportError:
    pio_site = os.environ.get("PIO_SITE_PACKAGES")
    if pio_site and os.path.isdir(pio_site):
        sys.path.insert(0, pio_site)
    import serial  # second try; let it raise if still missing

# Default serial port for a USB-attached T-Deck Plus on macOS. Override
# with PYXIS_SERIAL_PORT (eg "/dev/ttyUSB0" on Linux).
PORT = os.environ.get("PYXIS_SERIAL_PORT", "/dev/cu.usbmodem1101")
BAUD = 115200
HARNESS_LOG = "/tmp/tdeck-harness.log"
TDECK_LOG = "/tmp/tdeck-harness-tdeck.log"
ECHOBOT_LOG = "/tmp/echobot.log"
ECHOBOT_PY = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                          "lxmf_echo_bot.py")
# Interpreter for the echo bot subprocess. Defaults to the same Python running
# this harness (which run_e2e.sh selects, and which already has rns/lxmf
# importable via the bot's repo-path insert). Override with PYXIS_BOT_PY if the
# bot needs a different interpreter than the harness.
BOT_PY = os.environ.get("PYXIS_BOT_PY") or sys.executable
FAULT_MARKERS = (
    "Guru Meditation",
    "PANIC",
    "abort",
    "assertion",
    "rst:0x",
    "Reset reason:",
)
# T:OK count is the total since clear, while the device RX ring dumps at
# most 32 entries. Do not wait for detail lines the device cannot emit.
RX_DUMP_ENTRY_LIMIT = 32
RX_PREFIX_BYTES = 32
RX_STAGE_NAMES = frozenset({
    "callback_entry", "received", "telemetry_only", "save_failed",
    "saved", "rendered", "save_begin", "save_end",
})
_rx_request_counter = 0


def parse_rx_header(line):
    """Parse a count header, including the RX request/epoch generation."""
    if not line.startswith("T:OK count="):
        return None
    fields = {}
    for token in line.split()[1:]:
        if "=" not in token:
            return None
        key, value = token.split("=", 1)
        if key in fields:
            return None
        fields[key] = value
    try:
        header = {
            "count": int(fields["count"], 10),
            "epoch": int(fields.get("epoch", "0"), 10),
            "request": int(fields.get("req", "0"), 10),
            "boot_reset": int(fields.get("boot_reset", "0"), 10),
            "boot_step": int(fields.get("boot_step", "0"), 10),
        }
    except (KeyError, TypeError, ValueError):
        return None
    if header["count"] < 0 or header["epoch"] < 0 or header["request"] < 0:
        return None
    return header


def _rx_fields(text):
    fields = {}
    for token in text.split():
        if "=" not in token:
            return None
        key, value = token.split("=", 1)
        if key in fields:
            return None
        fields[key] = value
    return fields


def _parse_stage_memory(value):
    if value == "none":
        return {}
    samples = {}
    names = (
        "ram_free", "ram_largest", "psram_free", "psram_largest",
        "stack_bytes", "lvgl_stack_bytes",
    )
    for item in value.split(";"):
        stage, separator, raw_values = item.partition(":")
        if not separator or stage not in RX_STAGE_NAMES or stage in samples:
            return None
        values = raw_values.split(",")
        if len(values) != len(names):
            return None
        try:
            numbers = [int(number, 10) for number in values]
        except ValueError:
            return None
        if any(number < 0 for number in numbers):
            return None
        samples[stage] = dict(zip(names, numbers))
    return samples


def parse_rx_record(line):
    """Return a validated RX record, or None for malformed/stale data.

    New records carry a request, epoch, sequence, full-body length/CRC32 and
    at most 32 bytes of hex prefix.  A short printable body is also emitted
    as ``content=`` for compatibility with existing echo consumers.  The
    full-body CRC can be checked when that short body (or its complete prefix)
    is present; long records are checked against an expected CRC by the probe.
    Legacy ``T:RXMSG src=... content=...`` lines remain readable.
    """
    if not line.startswith("T:RXMSG "):
        return None
    tail = line[len("T:RXMSG "):]
    content = None
    if " req=" in tail:
        head, metadata = tail.rsplit(" req=", 1)
        metadata = "req=" + metadata
        if " content=" in head:
            source, content = head.split(" content=", 1)
            metadata = source + " " + metadata
        else:
            metadata = head + " " + metadata
    elif " content=" in tail:
        metadata, content = tail.split(" content=", 1)
    else:
        metadata = tail
    fields = _rx_fields(metadata)
    if fields is None or "src" not in fields:
        return None

    if "epoch" not in fields:
        if content is None or set(fields) != {"src"}:
            return None
        raw = content.encode("utf-8")
        return {
            "legacy": True, "raw": line, "src": fields["src"],
            "content": content, "prefix": raw[:RX_PREFIX_BYTES],
            "byte_length": len(raw), "crc32": None, "request": 0,
            "epoch": 0, "sequence": 0, "stages": frozenset(),
            "truncated": False, "stage_memory": {},
        }

    required = {
        "src", "req", "epoch", "seq", "bytes", "crc", "prefix",
        "truncated", "stages", "callback_ms", "save_ms", "ui_ms",
        "ram_free", "ram_largest", "psram_free", "psram_largest",
        "stack_bytes", "lvgl_stack_bytes", "loop",
    }
    if not required.issubset(fields):
        return None
    numeric = {
        "req": "request", "epoch": "epoch", "seq": "sequence",
        "bytes": "byte_length", "callback_ms": "callback_ms",
        "save_ms": "save_ms", "ui_ms": "ui_ms", "ram_free": "ram_free",
        "ram_largest": "ram_largest", "psram_free": "psram_free",
        "psram_largest": "psram_largest", "stack_bytes": "stack_bytes",
        "lvgl_stack_bytes": "lvgl_stack_bytes", "loop": "loop_step",
    }
    record = {"legacy": False, "raw": line, "src": fields["src"],
              "content": content}
    try:
        for key, output in numeric.items():
            record[output] = int(fields[key], 10)
        if len(fields["crc"]) != 8:
            return None
        record["crc32"] = int(fields["crc"], 16)
        record["truncated"] = int(fields["truncated"], 10)
        prefix_hex = fields["prefix"]
        if len(prefix_hex) % 2:
            return None
        prefix = bytes.fromhex(prefix_hex)
    except (TypeError, ValueError):
        return None
    if any(record[key] < 0 for key in numeric.values()):
        return None
    if record["truncated"] not in (0, 1):
        return None
    record["truncated"] = bool(record["truncated"])
    if len(prefix) > RX_PREFIX_BYTES:
        return None
    expected_prefix_bytes = min(record["byte_length"], RX_PREFIX_BYTES)
    if len(prefix) != expected_prefix_bytes:
        return None
    if record["truncated"] != (record["byte_length"] > RX_PREFIX_BYTES):
        return None
    stage_names = fields["stages"].split(",") if fields["stages"] else []
    if len(stage_names) != len(set(stage_names)) or any(
            name not in RX_STAGE_NAMES for name in stage_names):
        return None
    record["stages"] = frozenset(stage_names)
    record["stage_memory"] = _parse_stage_memory(fields.get("stage_memory", "none"))
    if record["stage_memory"] is None:
        return None
    record["prefix"] = prefix
    record["prefix_hex"] = prefix_hex

    if content is not None:
        try:
            raw_content = content.encode("ascii")
        except UnicodeEncodeError:
            return None
        if (record["truncated"] or raw_content != prefix or
                len(raw_content) != record["byte_length"]):
            return None
    elif record["byte_length"] <= RX_PREFIX_BYTES:
        raw_content = prefix
    else:
        raw_content = None
    if raw_content is not None and (zlib.crc32(raw_content) & 0xffffffff) != record["crc32"]:
        return None
    return record


def rx_record_durable(record):
    """Only a successful save is durable; receipt/render alone are not."""
    if record is None or record.get("legacy"):
        return False
    stages = record["stages"]
    return ("saved" in stages and "save_failed" not in stages
            and "telemetry_only" not in stages)


def rx_record_matches(record, expected_substring=None, *, expected_length=None,
                      expected_crc32=None, expected_prefix=None):
    if record is None:
        return False
    if expected_length is not None and record["byte_length"] != expected_length:
        return False
    if expected_crc32 is not None:
        if record["crc32"] is None or record["crc32"] != expected_crc32:
            return False
    if expected_prefix is not None:
        if isinstance(expected_prefix, str):
            expected_prefix = expected_prefix.encode("utf-8")
        if record["prefix"] != expected_prefix[:RX_PREFIX_BYTES]:
            return False
    if expected_substring is not None:
        if record["content"] is not None:
            text = record["content"]
        else:
            text = record["prefix"].decode("utf-8", errors="replace")
        if expected_substring not in text and expected_substring not in record["raw"]:
            return False
    return True


def parse_loop_record(line):
    """Parse a bounded loop-dispatch sample without retaining any payload."""
    if not line.startswith("T:LOOP "):
        return None
    fields = _rx_fields(line[len("T:LOOP "):])
    if fields is None:
        return None
    required = {"req", "epoch", "seq", "step", "elapsed_ms", "ram_free",
                "ram_largest", "psram_free", "psram_largest", "stack_bytes",
                "lvgl_stack_bytes"}
    if not required.issubset(fields):
        return None
    names = {"req": "request", "epoch": "epoch", "seq": "sequence",
             "step": "loop_step", "elapsed_ms": "elapsed_ms",
             "ram_free": "ram_free", "ram_largest": "ram_largest",
             "psram_free": "psram_free", "psram_largest": "psram_largest",
             "stack_bytes": "stack_bytes", "lvgl_stack_bytes": "lvgl_stack_bytes"}
    try:
        record = {output: int(fields[key], 10) for key, output in names.items()}
    except (TypeError, ValueError):
        return None
    if any(value < 0 for value in record.values()):
        return None
    return record


def is_fault_line(text):
    return any(marker in text for marker in FAULT_MARKERS)


def ts():
    return datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]


_log_lock = threading.Lock()
_log_fh = None


def log(category, msg):
    line = f"[{ts()}] [{category}] {msg}\n"
    with _log_lock:
        sys.stdout.write(line)
        sys.stdout.flush()
        if _log_fh is not None:
            _log_fh.write(line)
            _log_fh.flush()


class TDeck:
    """Serial driver: reset, command, parse response."""

    def __init__(self, port=PORT, baud=BAUD):
        self.ser = serial.Serial(port, baud, timeout=0.1)
        self._line_q = queue.Queue()           # raw text lines
        self._fault_q = queue.Queue()          # crash/reset evidence, never consumed by commands
        self._fault_lock = threading.Lock()    # atomic boot-to-soak monitor handoff
        self._tdeck_log = open(TDECK_LOG, "wb")
        self._stop = threading.Event()
        self._fault_monitor_armed = threading.Event()
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def reset(self):
        """Pulse DTR/RTS like esptool to reboot the ESP32 cleanly."""
        log("HARNESS", "Resetting T-Deck via DTR/RTS pulse")
        self.ser.dtr = False
        self.ser.rts = True
        time.sleep(0.1)
        self.ser.dtr = True
        self.ser.rts = False
        time.sleep(0.1)
        self.ser.dtr = False
        self.ser.rts = False

    def _read_loop(self):
        buf = b""
        while not self._stop.is_set():
            try:
                d = self.ser.read(4096)
            except Exception as e:
                log("HARNESS", f"Serial read error: {e}")
                self._record_fault_if_armed(f"Serial read error: {e}")
                return
            if not d:
                continue
            self._tdeck_log.write(d)
            self._tdeck_log.flush()
            buf += d
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                try:
                    text = line.rstrip(b"\r").decode("utf-8", errors="replace")
                except Exception:
                    text = repr(line)
                self._line_q.put(text)
                if is_fault_line(text):
                    self._record_fault_if_armed(text)

    def _record_fault_if_armed(self, text):
        """Record fault evidence atomically with the monitor-arm transition."""
        with self._fault_lock:
            if self._fault_monitor_armed.is_set():
                self._fault_q.put(text)

    def arm_fault_monitor(self):
        """Start treating every subsequent reset/crash line as a soak failure."""
        with self._fault_lock:
            while True:
                try:
                    self._fault_q.get_nowait()
                except queue.Empty:
                    break
            self._fault_monitor_armed.set()

    def drain_faults(self):
        """Return crash/reset evidence without competing with command responses."""
        out = []
        while True:
            try:
                out.append(self._fault_q.get_nowait())
            except queue.Empty:
                break
        return out

    def drain_lines(self):
        """Pop all currently-buffered lines (non-blocking)."""
        out = []
        while True:
            try:
                out.append(self._line_q.get_nowait())
            except queue.Empty:
                break
        return out

    def wait_for_line(self, predicate, timeout):
        """Block until a line matches predicate(text) or timeout."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = self._line_q.get(timeout=min(1.0, deadline - time.time()))
            except queue.Empty:
                continue
            if predicate(line):
                return line
        return None

    def send_command(self, cmd, response_timeout=10.0):
        """Send a `T:` command, wait for the next `T:OK` or `T:ERR` line.

        Returns the response line (without the `T:OK` / `T:ERR` prefix
        portion left intact for inspection), or None on timeout.
        """
        log("HARNESS-TX", cmd)
        # A previous command may have left terminal or multi-line responses
        # queued.  They belong to that request, not to this one.
        self.drain_lines()
        deadline = time.time() + response_timeout
        # Send
        self.ser.write((cmd + "\n").encode("utf-8"))
        self.ser.flush()
        # Read until we see a T:OK or T:ERR
        while time.time() < deadline:
            try:
                line = self._line_q.get(timeout=min(1.0, deadline - time.time()))
            except queue.Empty:
                continue
            if line.startswith("T:OK") or line.startswith("T:ERR"):
                log("HARNESS-RX", line)
                return line
        log("HARNESS", f"send_command({cmd!r}) timed out")
        return None

    def close(self):
        self._stop.set()
        self.ser.close()
        self._tdeck_log.close()


def wait_for_pyxis_boot(t, timeout=90):
    log("HARNESS", "Waiting for pyxis boot to complete...")
    line = t.wait_for_line(
        lambda L: "BOOT" in L and "ui_manager" in L and "END" in L,
        timeout,
    )
    if not line:
        return False
    log("HARNESS", f"Boot complete: {line}")
    return True


def wait_for_tcp_link(t, timeout=60):
    log("HARNESS", "Waiting for TCP interface to connect to rnsd...")
    line = t.wait_for_line(
        # Match the actual connection ("Connected to ..."), not interface/worker
        # startup. Matching "started" let the harness proceed (and drive the
        # announce) before the link was up, so the announce was lost and the
        # first direct message failed.
        lambda L: "TCPClientInterface" in L and "connected to" in L.lower(),
        timeout,
    )
    if line:
        log("HARNESS", f"TCP link up: {line}")
    else:
        log("HARNESS", "(TCP-link line not seen — continuing anyway, "
                       "pyxis may have already attached.)")
    return line is not None


def start_echobot(peer_hex=""):
    log("HARNESS", f"Launching echo bot (peer_hex={peer_hex})...")
    fh = open(ECHOBOT_LOG, "w")
    env = dict(os.environ)
    if peer_hex:
        # The bot uses this to proactively request_path() so it picks up
        # pyxis's cached announce from rnsd, even if rnsd's announce
        # rebroadcast limit was already reached when the bot connected.
        env["ECHOBOT_PEER_HEX"] = peer_hex
    proc = subprocess.Popen(
        [BOT_PY, ECHOBOT_PY],
        stdout=fh, stderr=subprocess.STDOUT,
        env=env,
    )
    return proc, fh


def echobot_announce_dest(echobot_log_path, timeout=20):
    """Read the echobot's own log to extract its delivery destination hash."""
    deadline = time.time() + timeout
    last = ""
    while time.time() < deadline:
        try:
            with open(echobot_log_path) as f:
                last = f.read()
        except FileNotFoundError:
            time.sleep(0.5)
            continue
        for line in last.splitlines():
            # `Delivery dest hash=<hex>.`
            if "Delivery dest hash=" in line:
                hex_part = line.split("Delivery dest hash=", 1)[1].rstrip(".").strip()
                # may have trailing punctuation
                hex_part = hex_part.split()[0].rstrip(".")
                return hex_part
        time.sleep(0.5)
    return None


def wait_for_path(t, dest_hex, timeout=120):
    log("HARNESS", f"Polling pyxis for path to bot {dest_hex}...")
    deadline = time.time() + timeout
    last_paths_dump = 0
    while time.time() < deadline:
        resp = t.send_command(f"T:HASPATH {dest_hex}", response_timeout=5)
        if resp and resp.startswith("T:OK 1"):
            log("HARNESS", "Pyxis has path to bot.")
            return True
        # Every 20s, dump T:PATHS to see what pyxis DOES know about
        if time.time() - last_paths_dump > 20:
            last_paths_dump = time.time()
            t.ser.write(b"T:PATHS\n")
            t.ser.flush()
            ok = t.wait_for_line(lambda L: L.startswith("T:OK count="), timeout=5)
            if ok:
                log("HARNESS", f"T:PATHS {ok}")
                # Drain the T:PATH lines that follow
                try:
                    count = int(ok.split("=", 1)[1])
                except Exception:
                    count = 0
                for _ in range(count):
                    p = t.wait_for_line(lambda L: L.startswith("T:PATH "), timeout=2)
                    if p:
                        log("HARNESS", f"   {p}")
        time.sleep(2.0)
    return False


def echobot_log_after(marker, predicate, timeout=30):
    """Wait until the echobot log has a line matching predicate appearing
    after `marker` (a substring known to be present already, used to
    avoid matching old log entries from a previous round)."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(ECHOBOT_LOG) as f:
                txt = f.read()
        except FileNotFoundError:
            time.sleep(0.5)
            continue
        if marker:
            mi = txt.find(marker)
            if mi < 0:
                time.sleep(0.5)
                continue
            txt = txt[mi + len(marker):]
        for line in txt.splitlines():
            if predicate(line):
                return line
        time.sleep(0.5)
    return None


def drain_and_log_faults(t):
    """Drain every recorded fault, including serial reader errors."""
    faults = t.drain_faults()
    for line in faults:
        log("HARNESS", f"FAULT detected: {line}")
    return faults


def observe_faults(t, duration):
    """Observe for duration, draining faults before and after each wait."""
    deadline = time.time() + duration
    while True:
        faults = drain_and_log_faults(t)
        if faults:
            return faults
        remaining = deadline - time.time()
        if remaining <= 0:
            return []
        time.sleep(min(0.1, remaining))


def poll_tdeck_rx(t, expected_substring, timeout=60, *, expected_length=None,
                  expected_crc32=None, expected_prefix=None):
    """Poll a request-tagged RX dump and return a validated matching line.

    Request IDs reject late replies from earlier polls.  Epoch and sequence
    checks reject records from before ``T:RXCLR`` or after ring wrap.  New
    records must have reached the durable ``saved`` stage; a receipt followed
    by ``save_failed`` is never a successful round trip.
    """
    global _rx_request_counter
    deadline = time.time() + timeout

    def matching_header(line):
        if line.startswith("T:ERR"):
            return True
        header = parse_rx_header(line)
        if header is None:
            return False
        # Accept the old untagged protocol only for old firmware/legacy lines.
        return (header["request"] == request or
                (header["request"] == 0 and header["epoch"] == 0))

    while time.time() < deadline:
        # Every unsuccessful dump gets a fresh request ID. A delayed reply from
        # an earlier attempt must not satisfy this attempt's tagged-header check.
        _rx_request_counter += 1
        request = _rx_request_counter
        t.drain_lines()
        log("HARNESS-TX", f"T:RX {request}")
        t.ser.write(f"T:RX {request}\n".encode("ascii"))
        t.ser.flush()
        remaining = deadline - time.time()
        if remaining <= 0:
            break
        ok_line = t.wait_for_line(matching_header, timeout=min(5.0, remaining))
        if not ok_line:
            remaining = deadline - time.time()
            if remaining > 0:
                time.sleep(min(2.0, remaining))
            continue
        if ok_line.startswith("T:ERR"):
            return None
        header = parse_rx_header(ok_line)
        if header is None:
            continue
        tagged = header["request"] != 0 or header["epoch"] != 0
        records_seen = 0
        expected_records = min(header["count"], RX_DUMP_ENTRY_LIMIT)
        while records_seen < expected_records and time.time() < deadline:
            remaining = deadline - time.time()
            if remaining <= 0:
                break
            line = t.wait_for_line(
                lambda L: L.startswith("T:RXMSG"),
                timeout=min(2.0, remaining),
            )
            if not line:
                break
            record = parse_rx_record(line)
            if record is None:
                continue
            if tagged:
                if record["legacy"]:
                    continue
                if (record["request"] != header["request"] or
                        record["epoch"] != header["epoch"]):
                    continue
            # Only records for this request/epoch consume the dump budget.
            # A late record must not hide a valid record behind it.
            records_seen += 1
            if tagged and not rx_record_durable(record):
                continue
            if rx_record_matches(
                    record, expected_substring, expected_length=expected_length,
                    expected_crc32=expected_crc32, expected_prefix=expected_prefix):
                log("HARNESS", f"Pyxis RX confirmed: {line}")
                return line
        remaining = deadline - time.time()
        if remaining > 0:
            time.sleep(min(2.0, remaining))
    return None


def poll_tdeck_loop(t, timeout=10):
    """Return validated loop-dispatch samples for one request generation."""
    global _rx_request_counter
    _rx_request_counter += 1
    request = _rx_request_counter
    deadline = time.time() + timeout
    t.drain_lines()
    log("HARNESS-TX", f"T:LOOP {request}")
    t.ser.write(f"T:LOOP {request}\n".encode("ascii"))
    t.ser.flush()

    def matching_header(line):
        if line.startswith("T:ERR"):
            return True
        header = parse_rx_header(line)
        return header is not None and header["request"] == request

    while time.time() < deadline:
        remaining = deadline - time.time()
        if remaining <= 0:
            break
        ok_line = t.wait_for_line(matching_header, timeout=min(5.0, remaining))
        if not ok_line:
            continue
        if ok_line.startswith("T:ERR"):
            return []
        header = parse_rx_header(ok_line)
        if header is None or header["count"] == 0:
            return []
        records = []
        expected_records = min(header["count"], RX_DUMP_ENTRY_LIMIT)
        while len(records) < expected_records and time.time() < deadline:
            remaining = deadline - time.time()
            if remaining <= 0:
                break
            line = t.wait_for_line(
                lambda L: L.startswith("T:LOOP "),
                timeout=min(2.0, remaining),
            )
            if not line:
                break
            record = parse_loop_record(line)
            if (record is not None and record["request"] == request
                    and record["epoch"] == header["epoch"]):
                records.append(record)
        if records:
            return records
    return []


def main():
    global _log_fh
    parser = argparse.ArgumentParser()
    parser.add_argument("--soak-hours", type=float, default=0.0,
                        help="0 = one pass of each method + the bz2 probe (default); "
                             ">0 loops the round-trip tests for a soak")
    parser.add_argument("--cadence", type=float, default=30,
                        help="seconds between message rounds")
    parser.add_argument("--no-reset", action="store_true",
                        help="don't pulse DTR (use if pyxis is already booted)")
    args = parser.parse_args()

    _log_fh = open(HARNESS_LOG, "w")
    log("HARNESS", f"Harness starting; soak target = {args.soak_hours} hours")

    # 1. Open T-Deck serial, reset, wait for boot
    t = TDeck()
    if not args.no_reset:
        t.reset()

    if not wait_for_pyxis_boot(t, timeout=90):
        log("HARNESS", "FAILED: pyxis boot did not complete in 90s")
        t.close()
        return 1

    # The reset above is intentional. Arm after boot so every later reset,
    # crash, or serial reader error is visible, including during the probe.
    t.arm_fault_monitor()
    wait_for_tcp_link(t, timeout=30)
    time.sleep(2.0)

    pyxis_dest_resp = t.send_command("T:DEST", response_timeout=5)
    if not pyxis_dest_resp or not pyxis_dest_resp.startswith("T:OK"):
        log("HARNESS", f"FAILED: T:DEST returned {pyxis_dest_resp}")
        t.close()
        return 1
    pyxis_dest = pyxis_dest_resp.split(" ", 1)[1].strip()
    log("HARNESS", f"Pyxis delivery dest = {pyxis_dest}")

    # 2. Start echo bot AFTER pyxis is up. Pass pyxis's destination
    # hash so the bot can proactively request_path() and pick up
    # the cached announce from rnsd.
    bot, bot_fh = start_echobot(peer_hex=pyxis_dest)
    bot_dest = echobot_announce_dest(ECHOBOT_LOG, timeout=20)
    if not bot_dest:
        log("HARNESS", "FAILED: could not extract bot destination hash")
        bot.terminate()
        t.close()
        return 1
    log("HARNESS", f"Echo bot delivery dest = {bot_dest}")

    # 3. Wait for pyxis to learn the bot's path
    if not wait_for_path(t, bot_dest, timeout=120):
        log("HARNESS", "FAILED: pyxis never learned bot's path")
        bot.terminate()
        t.close()
        return 1

    # 3b. Drive pyxis to announce so the bot learns pyxis's identity
    # for echo construction. Two ways the bot can end up with the
    # identity: (a) live announce delivered through rnsd while the bot
    # is connected — fires our announce_handler and we log "Announce
    # RX" — or (b) a path-response from rnsd's cache when the bot
    # calls RNS.Transport.request_path (which the bot does eagerly
    # for ECHOBOT_PEER_HEX). Path (b) populates Identity.recall but
    # doesn't always fire the announce_handler (path-response
    # delivery is gated on `receive_path_responses` and hits a thread
    # boundary). So treat "bot has pyxis path" OR "bot logged Announce
    # RX" as either-or success. Drive a few T:ANN cycles to give path
    # (a) a chance and not just rely on the eager request_path.
    log("HARNESS", "Driving pyxis to announce, "
                   "waiting for bot to learn pyxis's identity...")
    bot_saw_pyxis = False
    for attempt in range(6):
        t.send_command("T:ANN", response_timeout=5)
        # Either: bot's announce_handler fired (live announce) OR
        # bot's eager request_path landed (path-response → cached
        # announce → Identity.remember). The latter logs "Path to
        # peer <hex> known via cached announce" via the
        # peer_path_acquirer thread.
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                with open(ECHOBOT_LOG) as f:
                    txt = f.read()
            except FileNotFoundError:
                txt = ""
            if (("Announce RX:" in txt and pyxis_dest in txt)
                    or f"Path to peer {pyxis_dest} known" in txt):
                bot_saw_pyxis = True
                break
            time.sleep(0.5)
        if bot_saw_pyxis:
            log("HARNESS", "Bot has pyxis identity (via announce or path-response)")
            break
        log("HARNESS", f"  attempt {attempt+1}: bot not yet — re-announce")
    if not bot_saw_pyxis:
        log("HARNESS", "FAILED: bot never learned pyxis's identity — "
                       "echoes will fail")
        bot.terminate()
        t.close()
        return 1

    fails = 0
    successes = 0

    # 4. bz2-on-receive probe — the graft's riskiest new code. Send a short
    #    "BZ2PROBE" trigger (fits the USB-CDC single-line limit); the echo bot
    #    replies with a ~1.5KB highly-compressible payload.  The device retains
    #    only a bounded prefix, full byte length and CRC32, so verify those
    #    values instead of expecting the old full-payload T:RX line.
    bz2_body = "BZ2OK:" + ("ABCDABCDABCDABCD" * 96)
    bz2_bytes = bz2_body.encode("ascii")
    bz2_crc = zlib.crc32(bz2_bytes) & 0xffffffff
    log("HARNESS", "=== bz2-on-receive probe ===")
    with open(ECHOBOT_LOG) as f:
        probe_marker = f.read()[-256:]
    probe_resp = t.send_command(f"T:SEND {bot_dest} BZ2PROBE", response_timeout=10)
    if probe_resp and probe_resp.startswith("T:OK"):
        bot_rx = echobot_log_after(
            probe_marker,
            lambda L: "Message RX:" in L and "BZ2PROBE" in L,
            timeout=60,
        )
        if not bot_rx:
            log("HARNESS", "FAIL [bz2-probe]: bot never received BZ2PROBE trigger")
            fails += 1
        else:
            compression_line = echobot_log_after(
                probe_marker,
                lambda L: "Echo resource compression=" in L,
                timeout=20,
            )
            compression_skipped = compression_line is None
            compression_ok = not compression_skipped
            if compression_skipped:
                log("HARNESS", "SKIP [bz2-probe]: peer compression mode unavailable")
            elif "compression=bz2" not in compression_line:
                compression_ok = False
                log("HARNESS", f"FAIL [bz2-probe]: expected peer bz2 compression, got {compression_line}")
            else:
                log("HARNESS", f"PASS [bz2-probe]: {compression_line}")

            rx = poll_tdeck_rx(
                t, "BZ2OK:", timeout=90, expected_length=len(bz2_bytes),
                expected_crc32=bz2_crc, expected_prefix=bz2_bytes[:RX_PREFIX_BYTES],
            )
            record = parse_rx_record(rx) if rx else None
            record_valid = (record is not None and not record["legacy"]
                            and rx_record_durable(record))
            if compression_skipped:
                if record_valid:
                    log("HARNESS", "SKIP [bz2-probe]: bounded record validated; "
                                   "compression mode unavailable")
                else:
                    log("HARNESS", f"FAIL [bz2-probe]: no valid durable bounded record "
                                   f"(got {rx!r}) — check decompression/persistence")
                    fails += 1
            elif not compression_ok:
                fails += 1
            elif record_valid:
                log("HARNESS", f"PASS [bz2-probe]: bounded decompressed record "
                               f"bytes={record['byte_length']} "
                               f"crc32={record['crc32']:08x} "
                               f"prefix_bytes={len(record['prefix'])}")
                successes += 1
            else:
                log("HARNESS", f"FAIL [bz2-probe]: no valid durable bounded record "
                               f"(got {rx!r}) — check decompression/persistence")
                fails += 1
            loop_records = poll_tdeck_loop(t, timeout=10)
            if not loop_records:
                log("HARNESS", "FAIL [stage-metrics]: no loop dispatch records")
                fails += 1
            else:
                latest = loop_records[-1]
                log("HARNESS", f"PASS [stage-metrics]: loop={latest['loop_step']} "
                               f"elapsed_ms={latest['elapsed_ms']} "
                               f"stack_bytes={latest['stack_bytes']} "
                               f"lvgl_stack_bytes={latest['lvgl_stack_bytes']}")
        t.send_command("T:RXCLR", response_timeout=5)
    else:
        log("HARNESS", f"FAIL [bz2-probe]: T:SEND BZ2PROBE returned {probe_resp!r}")
        fails += 1

    probe_faults = drain_and_log_faults(t)
    if probe_faults:
        fails += len(probe_faults)
        bot.terminate()
        bot_fh.close()
        t.close()
        return 1

    # 5. Round-trip tests. DIRECT + OPPORTUNISTIC always run; PROPAGATED runs
    #    only when PYXIS_PROPAGATION_NODE_HEX is set (deployment-specific hash
    #    kept out of source). Runs one pass minimum, then loops for --soak-hours.
    #    The monitor was armed after intentional boot and before this probe;
    #    every subsequent crash, reset, or serial error is a stability failure.
    deadline = time.time() + args.soak_hours * 3600
    round_n = 0
    payloads = [
        ("direct-short",         "T:SEND",    "hi t-deck"),
        ("direct-medium",        "T:SEND",    "this is a 100-char-ish payload to verify pyxis can frame a 1-packet LXMF message cleanly y"),
        ("opportunistic-short",  "T:SENDOPP", "opp t-deck"),
        ("opportunistic-medium", "T:SENDOPP", "opp 100-char payload should fit a single LXMF packet without any link establishment xx"),
    ]

    propagation_node_hex = os.environ.get("PYXIS_PROPAGATION_NODE_HEX", "").strip()
    if propagation_node_hex:
        log("HARNESS", f"Configuring propagation node on pyxis: {propagation_node_hex}")
        set_resp = t.send_command(f"T:SETPROP {propagation_node_hex} 16", response_timeout=5)
        if not set_resp or not set_resp.startswith("T:OK"):
            log("HARNESS", f"WARN: T:SETPROP failed: {set_resp!r}")
        if not wait_for_path(t, propagation_node_hex, timeout=60):
            log("HARNESS", "WARN: pyxis never learned PN path; propagation rounds will fail")
        else:
            log("HARNESS", "Waiting for PN identity to land in recall cache...")
            identity_deadline = time.time() + 60
            while time.time() < identity_deadline:
                r = t.send_command(f"T:RECALL {propagation_node_hex}", response_timeout=5)
                if r and "size=" in r and int(r.split("size=", 1)[1].split()[0]) > 0:
                    log("HARNESS", f"PN identity known: {r}")
                    break
                time.sleep(2.0)
        payloads.append(("propagation-short", "T:SENDPROP", "prop t-deck"))
    else:
        log("HARNESS", "No PYXIS_PROPAGATION_NODE_HEX set — skipping PROPAGATED rounds")

    first_pass = True
    while first_pass or time.time() < deadline:
        first_pass = False
        round_n += 1
        for label, send_cmd, content in payloads:
            log("HARNESS", f"=== Round {round_n} / {label} ===")
            expected_echo = ("echo: " + content).encode("ascii")
            expected_echo_crc = zlib.crc32(expected_echo) & 0xffffffff
            # Mark current echobot log so we only look at lines after this point
            with open(ECHOBOT_LOG) as f:
                marker_text = f.read()
            marker = marker_text[-256:] if len(marker_text) > 256 else marker_text

            # 4a. T-Deck → Bot
            send_resp = t.send_command(f"{send_cmd} {bot_dest} {content}", response_timeout=10)
            if not send_resp or not send_resp.startswith("T:OK"):
                log("HARNESS", f"FAIL [{label}]: T:SEND returned {send_resp}")
                fails += 1
                continue
            # Parse the message hash so we can poll state
            try:
                msg_hash = send_resp.split("hash=", 1)[1].split()[0]
            except Exception:
                msg_hash = None
                log("HARNESS", f"WARN [{label}]: could not parse msg_hash from {send_resp}")

            # Wait for bot to log RX
            rx_line = echobot_log_after(
                marker,
                lambda L: "Message RX:" in L and "from=" + pyxis_dest in L,
                timeout=60,
            )
            if not rx_line:
                log("HARNESS", f"FAIL [{label}]: bot never received from pyxis")
                fails += 1
                continue
            log("HARNESS", f"OK  [{label}]: bot RX: {rx_line.strip()}")

            # Wait for echo back
            echo_line = echobot_log_after(
                marker,
                lambda L: "Echo queued for delivery" in L
                          or "Echo SENT" in L or "Echo DELIVERED" in L,
                timeout=20,
            )
            if not echo_line:
                log("HARNESS", f"WARN [{label}]: bot did not log echo send "
                               f"(may still arrive)")

            # For PROPAGATED rounds the bot's echo doesn't go directly
            # to pyxis — it gets uploaded to the PN first, then pyxis
            # has to sync down. Wait for the bot's "Echo DELIVERED" (or
            # "Echo SENT") log line before kicking a sync, then retry
            # sync a few times because the first sync after bot upload
            # can race the PN's index update.
            if send_cmd == "T:SENDPROP":
                upload_line = echobot_log_after(
                    marker,
                    lambda L: ("Echo DELIVERED" in L
                               or "Echo SENT" in L
                               or "Echo queued" in L),
                    timeout=20,
                )
                # Echo "DELIVERED" for PROPAGATED in python LXMF means
                # uploaded to PN. Even after that the PN index update
                # can lag a few seconds, so we give it a small grace
                # period.
                if upload_line and ("DELIVERED" in upload_line
                                    or "SENT" in upload_line):
                    log("HARNESS", "  Bot uploaded echo to PN; "
                                   "waiting 3s for PN to index it")
                    time.sleep(3)
                else:
                    log("HARNESS", "  WARN: didn't see echo upload; "
                                   "syncing anyway and hoping for the best")

                # Try up to 4 sync rounds. Each call to T:SYNCPROP
                # restarts the FSM if it's idle/complete/failed; we
                # poll T:SYNCSTATE until PR_COMPLETE (=6) or FAILED (=7).
                for sync_attempt in range(4):
                    log("HARNESS",
                        f"  T:SYNCPROP attempt {sync_attempt + 1}/4")
                    t.send_command("T:SYNCPROP", response_timeout=5)
                    sync_deadline = time.time() + 30
                    while time.time() < sync_deadline:
                        sresp = t.send_command("T:SYNCSTATE",
                                               response_timeout=5)
                        if sresp and ("state=6" in sresp
                                      or "state=7" in sresp):
                            break
                        time.sleep(2)
                    # Quick peek for the echo before kicking another sync
                    quick_match = poll_tdeck_rx(
                        t, "echo:", timeout=5,
                        expected_length=len(expected_echo),
                        expected_crc32=expected_echo_crc,
                        expected_prefix=expected_echo[:RX_PREFIX_BYTES],
                    )
                    if quick_match:
                        break

            # Wait for pyxis to RX the echo
            rx_timeout = 60 if send_cmd != "T:SENDPROP" else 30
            rx_match = poll_tdeck_rx(
                t, "echo:", timeout=rx_timeout,
                expected_length=len(expected_echo),
                expected_crc32=expected_echo_crc,
                expected_prefix=expected_echo[:RX_PREFIX_BYTES],
            )
            if not rx_match:
                log("HARNESS", f"FAIL [{label}]: pyxis never received echo")
                fails += 1
                continue
            log("HARNESS", f"OK  [{label}]: pyxis RX echo: {rx_match}")

            # Clear the pyxis RX ring so the next round starts clean
            t.send_command("T:RXCLR", response_timeout=5)

            successes += 1
            log("HARNESS", f"=== Round {round_n} / {label}: PASS "
                           f"(total: {successes} pass, {fails} fail) ===")

        # The serial reader mirrors fault lines before command polling can
        # consume them. Observe the whole cadence interval, including its end,
        # so a late reset cannot be hidden by the final success report.
        faults = observe_faults(t, args.cadence)
        if faults:
            fails += len(faults)
            deadline = 0
            break

    final_faults = drain_and_log_faults(t)
    fails += len(final_faults)
    log("HARNESS", f"Soak complete. successes={successes} fails={fails}")
    bot.terminate()
    bot_fh.close()
    t.close()
    return 0 if fails == 0 and successes > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
