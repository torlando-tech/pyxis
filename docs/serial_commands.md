# Pyxis serial commands

USB-CDC-driven test/debug command surface, gated behind `-DPYXIS_TEST_HOOKS`
in `platformio.ini`. All commands and responses live on the same line-oriented
serial channel as the regular log stream — host scripts are expected to skip
non-`T:` lines while reading replies.

## Convention

- **Request:** `T:<NAME>[ <args>]\n` — sent to pyxis on the USB-CDC port (115200 8N1).
- **Reply:** every command emits exactly one of:
  - `T:OK [<payload>]` — success
  - `T:ERR <reason>` — failure
- A few commands stream multiple lines (e.g. `T:PATHS`, `T:RX`, `T:LOOP`,
  `T:SCREENSHOT`). Each emits `T:OK` first with a count, then per-item lines,
  then nothing more until the next request.
- Hex args are unprefixed (`abcdef…`) and accepted at full length unless
  otherwise noted (most are 16 bytes / 32 hex chars for LXMF destination hashes).

If `T:ERR unknown cmd <X>` comes back, the build either lacks `PYXIS_TEST_HOOKS`
or `<X>` is misspelled.

## Commands

### Identity, addresses, paths

| Command | Args | Reply | Notes |
|---|---|---|---|
| `T:ID` | — | `T:OK <hex>` | Local Reticulum identity hash (32 hex). |
| `T:DEST` | — | `T:OK <hex>` | LXMF delivery destination hash (16 hex). |
| `T:LXSTDEST` | — | `T:OK <hex>` | LXST telephony destination hash. Used to share with the test bot before `T:CALL`. |
| `T:ANN` | — | `T:OK announced` | Force paired fresh LXMF delivery and LXST telephony announces. |
| `T:ANNLXST` | — | `T:OK announced` | Force only a fresh LXST telephony announce for protocol diagnostics. Normal announce paths publish LXMF and LXST together. |
| `T:PATHS` | — | `T:OK count=N` then `T:PATH <hex>` per row | Dump the in-memory path table. |
| `T:HASPATH` | `<hex>` | `T:OK 0/1 mem=0/1 mem_count=N` | Has-path check + diagnostic split between disk-backed `Transport::has_path` and the in-memory `_path_table`. |
| `T:RECALL` | `<hex>` | `T:OK <hex>` or `T:ERR not recallable` | Try to resolve `<hex>` to its identity hash via `Identity::recall`. |
| `T:HASIDENTITY` | `<hex>` | `T:OK 0/1` | Boolean check whether pyxis has a recallable identity for `<hex>`. |

### Send / receive

| Command | Args | Reply | Notes |
|---|---|---|---|
| `T:SEND` | `<hex_dest> <text>` | `T:OK <hash>` | Send LXMF message via DIRECT (link). Reply is the message hash. |
| `T:SENDOPP` | `<hex_dest> <text>` | `T:OK <hash>` | Same but OPPORTUNISTIC (single packet). |
| `T:STATE` | `<msg_hash>` | `T:OK <state>` | Outbound message state: `OUTBOUND` / `SENDING` / `SENT` / `DELIVERED` / `FAILED`. |
| `T:RX` | `[request_id]` | `T:OK count=N epoch=E req=R boot_reset=B boot_step=S` then bounded `T:RXMSG` records | Dump received-message metadata, oldest retained entry first. The optional request ID rejects late replies. |
| `T:RXCLR` | — | `T:OK cleared` | Clear RX and loop rings and advance the epoch; stale records from the old epoch are ignored. |
| `T:LOOP` | `[request_id]` | `T:OK count=N epoch=E req=R boot_reset=B boot_step=S` then `T:LOOP` records | Dump bounded loop-dispatch timing and memory/stack samples; no message bodies are included. |

#### Bounded receive and stage records

`T:RXMSG` contains `src`, `req`, `epoch`, `seq`, `bytes`, `crc`, `prefix`,
`truncated`, `stages`, timing fields, and memory/stack fields. `bytes` is the
full content length and `crc` is its IEEE CRC32. `prefix` is at most 32 bytes
encoded as hex; `truncated=1` means the body was longer than that prefix. A
short, printable body is also emitted as `content=` for existing short-echo
consumers. Records live only in RAM; receiving a packet does not write flash
or log its full body.

The stage mask distinguishes `callback_entry`, `received`, `telemetry_only`,
`save_failed`, `saved`, `rendered`, `save_begin`, and `save_end`. `saved` is
the durable-success stage; a record with `save_failed` is never durable even
if it also has `received`. `telemetry_only` returns before persistence or UI
rendering. `rendered` is recorded only for an immediate visible-chat update;
a deferred conversation-list refresh is not reported as rendered.
`callback_ms` is the receive-callback entry-to-exit duration, including its
persistence and UI work; `save_ms` and `ui_ms` are elapsed milliseconds for
their respective stages.
`ram_free`/`ram_largest` and `psram_free`/`psram_largest` are bytes;
`stack_bytes` and `lvgl_stack_bytes` are raw ESP-IDF stack high-water-mark
bytes (not scaled words). `stage_memory` retains a bounded sample for each
observed stage as `stage:ram_free,ram_largest,psram_free,psram_largest,stack_bytes,lvgl_stack_bytes`,
separated by semicolons; the unqualified memory fields remain the latest
sample for compatibility. `loop` reuses the main-loop step number, and the
header carries the boot reset reason and last boot breadcrumb step for panic
correlation. `T:LOOP` records additionally carry `elapsed_ms` for dispatch.

The host harness captures raw serial output externally. When hardware is
available, use the matching ELF to decode panic frames; a missing UI callback
should be investigated using the transport-boundary `T:LOOP` samples before
adding more receive-path logging.

### Propagation (offline-tolerant delivery)

| Command | Args | Reply | Notes |
|---|---|---|---|
| `T:SETPROP` | `<hex_dest> <cost>` | `T:OK` | Configure outbound propagation node hash + LXMF stamp cost. |
| `T:SENDPROP` | `<hex_dest> <text>` | `T:OK <hash>` | Send PROPAGATED via the configured propagation node. |
| `T:SYNCPROP` | — | `T:OK` | Kick off an inbound sync from the configured propagation node. |
| `T:SYNCSTATE` | — | `T:OK <state>` | Current `PR_*` state of the propagation-sync FSM. |

### Voice / LXST telephony

| Command | Args | Reply | Notes |
|---|---|---|---|
| `T:CALL` | `<hex_dest>` | `T:OK` or `T:ERR` | Initiate outgoing LXST call. |
| `T:CALL_ANSWER` | — | `T:OK` | Accept an incoming ring. Only valid in state `RING`. |
| `T:CALL_HANGUP` | — | `T:OK` | Tear down the active call. |
| `T:CALL_STATE` | — | `T:OK <state>` | Current call FSM state name. |
| `T:CALL_STATS` | — | `T:OK …` | Audio frame counters for the most recent call. |
| `T:CALL_QOS` | — | `T:OK …` | Wire-level audio fidelity counters (decoded RMS, frame loss, etc). |
| `T:CALL_PROFILE` | `[hex]` | `T:OK <hex>` | Get (no arg) or set (hex arg) the production Codec2 profile. Only `0x10` ULBW (700C) is supported. |
| `T:CALL_INJECT` | `<on\|off> [freq_hz] [amp_pct]` | `T:OK inject=<on/off> freq=<f> amp=<a>` | Replace mic capture with a synthesized sine wave for the active call. Useful for end-to-end audio fidelity checks against a bot that decodes pyxis's audio frames. Defaults: 1000 Hz, amp 0.5. |

### BLE interface

| Command | Args | Reply | Notes |
|---|---|---|---|
| `T:BLE` | `on\|off` | `T:OK ble=<on/off>` | Toggle the BLE Mesh interface at runtime AND persist the setting (NVS namespace `settings`, key `ble_en`). |

### UI / docs

| Command | Args | Reply | Notes |
|---|---|---|---|
| `T:SHOW` | `<screen>` | `T:OK shown <screen>` | Switch the active LVGL screen. Names: `conversation_list` (alias `home`), `compose`, `announces`, `status`, `settings`, `propagation_nodes`. |
| `T:SCREENSHOT` | — | Multi-line; see below | Capture the active screen as RGB565 and base64-dump it. |

#### `T:SCREENSHOT` wire format

```
T:SCREENSHOT BEGIN W=320 H=240 FMT=rgb565be BYTES=153600
<base64 line, ≤76 chars>
<base64 line>
…
T:SCREENSHOT END
```

`FMT` carries the byte order — `rgb565be` when `LV_COLOR_16_SWAP=1` is set in
`lib/lv_conf.h` (the current default for the ST7789 panel), `rgb565le`
otherwise. The host script (`screenshot.py`) reads until `END`, filters out
any interleaved log lines (heap heartbeats, BLE stats), validates the byte
count matches the header, and writes a PNG.

Throughput: ~205 KB base64 over CDC at 115200 baud → roughly 18s per shot.
Bumping baud or compressing on-device (zlib via the vendored bz2 path) is the
obvious win if this becomes a hot path.

## Host-side helpers

- **`screenshot.py`** — auto-detects the pyxis port, sends `T:SCREENSHOT`,
  decodes RGB565, writes a PNG. `--port` / `--out` flags. See file header for
  full usage.

(More host helpers welcome — keep them thin wrappers around `T:` so the
device-side surface stays the source of truth.)

## Adding a new command

1. New `else if (cmd == "T:NEWTHING") { … }` block under
   `process_test_command` in `src/main.cpp` (gated behind `PYXIS_TEST_HOOKS`).
2. Reply with exactly one terminal line — `T:OK <payload>` on success or
   `T:ERR <reason>` on failure. Multi-line streams should emit a
   `T:OK count=N` header so the host knows how many follow-up lines to read.
3. Document the command in this file under the right section, and link from
   any host script that drives it.
