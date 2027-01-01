# Pyxis tests

Use **Python 3.11** and **Node 22** to match CI. `.github/workflows/test.yml` is the authoritative setup; do not rely on a machine-specific Python installation or stale suite totals.

## 1. Pyxis-unique pytest suite

### Subsystem map

“Owner” below means the source file or directory that owns the behavior, not a person. Host tests are focused starting points; the device column states what they do not prove.

| Subsystem | Owner / source of truth | Focused host check | Device or prerequisite requirement |
| --- | --- | --- | --- |
| Transport | `src/main.cpp`, `src/TCPClientInterface.cpp`, `src/HDLC.h`; router code in `deps/microReticulum/` | `python3 -m pytest tests/native/test_hdlc.py tests/native/test_router_single_owner.py -q` | T-Deck LoRa/USB serial for radio validation. NomadNet/TCP also needs the [x86 real-peer prerequisites](#lvgl-and-x86-peer-gates); host HDLC tests do not prove radio or link behavior. |
| BLE | `lib/ble_interface/` (fragmenter, reassembler, peer manager, operation queue, NimBLE platform) | `python3 -m pytest tests/native/test_ble_fragmenter.py tests/native/test_ble_peer_manager.py tests/native/test_ble_operation_queue.py -q` | A BLE-capable T-Deck and peer for GATT/radio validation. Host tests cover fragmentation and state machines, not over-the-air timing. |
| Audio | `lib/lxst_audio/`; call helpers in `lib/tdeck_ui/UI/LXMF/` | `python3 -m pytest tests/native/test_audio_filters.py tests/native/test_ring_buffers.py -q` | T-Deck Plus I2S/ES7210 audio hardware, microphone, and headphones for call validation. LXST interop additionally requires Python LXST and `pycodec2`; see [interop prerequisites](#2-lxst-audio-interop-tests). |
| Storage | `lib/tdeck_ui/Telemetry/`, `lib/tdeck_ui/Hardware/TDeck/MapTileStore*`, `lib/storage/`; pinned microStore | `python3 -m pytest tests/native/test_location_persistence.py tests/native/test_littlefs_initialization_policy.py tests/build_scripts/test_patch_littlefs_paths.py -q` | T-Deck LittleFS and SD card for mount, persistence, and failure testing. POSIX/policy host tests do not prove flash or SD behavior. |
| Maps | `lib/tdeck_ui/Hardware/TDeck/MapTile*`, `lib/tdeck_ui/UI/LXMF/Map*`, `docs/flasher/js/map-installer.js`, `tools/maps/build_map_pack.py` | `python3 -m pytest tests/native/test_map_projection.py tests/native/test_map_tile_store.py -q`<br>`node --test tests/web/test_map_installer.mjs` | T-Deck SD card and Wi-Fi for installation/download testing. Node 22 is required for the browser contract; host tests do not validate device storage or network downloads. |
| UI | `lib/tdeck_ui/UI/LXMF/UIManager.cpp`, `ChatScreen.cpp`, `ConversationListScreen.cpp`, and `src/main.cpp` | `python3 -m pytest tests/native/test_display_name.py tests/build_scripts/test_message_persistence_contract.py tests/build_scripts/test_chat_scroll_contract.py tests/build_scripts/test_inbound_signature_drop.py tests/build_scripts/test_location_message_policy_integration.py -q` | T-Deck display, touch/trackball, and USB serial for LVGL/task timing. Host and source-contract tests do not prove display responsiveness. |
| Release pins | `platformio.ini`, `tools/audit_release_build.py`, `.github/workflows/build-check.yml`, `.github/workflows/release-firmware.yml` | `python3 -m pytest tests/build_scripts/test_release_build_contract.py tests/build_scripts/test_tdeck_environment_isolation.py -q` | Build `tdeck-release`, then flash/boot a T-Deck for hardware validation. A CI build alone is not device validation. |

### Optional Sideband reference vectors

Track `test_vectors_match_pinned_sideband_commit` in
[tests/reference/test_sideband_location_vectors.py](reference/test_sideband_location_vectors.py)
with [tests/fixtures/location_telemetry_vectors.json](fixtures/location_telemetry_vectors.json).
It requires an authoritative Sideband checkout at commit
`2000d81a44bff57e3b3cb7d45915ba29bbde4e18`; set `SIDEBAND_SRC` to that checkout.
Without it, the test skips. The separate fixture-schema test does not need that
checkout. This optional reference test is not in the CI pytest command, which
covers `tests/build_scripts` and `tests/native`; do not claim CI coverage.

## Shared invariants

These are architecture contracts, not optional style preferences:

- **One router/store owner:** the main loop owns router processing and store I/O. Do not duplicate router pumping in LVGL callbacks or UI tasks. See [router ownership](native/test_router_single_owner.py).
- **Off-lock disk I/O:** disk I/O stays outside the LVGL lock. Use the existing main-loop service/mailbox handoff rather than doing persistence in a render callback. See [message persistence](build_scripts/test_message_persistence_contract.py) and [chat scrolling](build_scripts/test_chat_scroll_contract.py).
- **Message policy:** preserve signature filtering ([inbound signature drop](build_scripts/test_inbound_signature_drop.py)) and telemetry-only handling ([location policy integration](build_scripts/test_location_message_policy_integration.py)). Mixed text and telemetry must not be conflated with telemetry-only messages.
- **Persistence and history:** durable save must complete before chat display, and the existing chat/NomadNet history format must remain unchanged. See [persistence contracts](build_scripts/test_message_persistence_contract.py) and [NomadNet history](../lib/tdeck_ui/UI/LXMF/NomadNetHistory.h).
- **Release safety:** test hooks and private test endpoints remain excluded from release builds. See [release contract](build_scripts/test_release_build_contract.py) and [environment isolation](build_scripts/test_tdeck_environment_isolation.py).
- **Immutable firmware pins:** never track a moving `master` (or another branch) in firmware `lib_deps`. Git dependencies must use full commit SHAs; registry dependencies must retain the exact version constraints recorded in `platformio.ini` (for example, `lvgl/lvgl@8.4.0`). Do not replace registry version pins with branch names or moving refs. Update pins deliberately and validate the resulting firmware on device.

## Generated and dependency-owned files

- **Never edit `.pio/` or its contents.** `.pio/build/` contains build outputs. `.pio/libdeps/<env>/` contains PlatformIO-resolved sources, including LVGL, microReticulum, microStore, and microLXMF; LVGL is patched by the repository’s patch script. Resolve or rebuild through PlatformIO instead of hand-patching these copies.
- `deps/microReticulum/` is a **submodule checkout**, not a generated `.pio` directory. Do not use an in-place submodule edit as a parent-repository fix; change the pinned dependency through its own review and update the pin deliberately.
- Checked-in generated assets are not hand-editable: `lib/tdeck_ui/Hardware/TDeck/SplashImage.h` is produced by `generate_splash.py`, and `lib/tdeck_ui/UI/Fonts/nomadnet_font_*.c` are produced by `tools/fonts/generate_nomadnet_fonts.py`. Regenerate intentionally with the owning tool and review the generated diff.
- `docs/flasher/firmware/` and `compile_commands.json` are generated/ignored outputs; do not edit or commit them as source.

## CI host setup

The `pyxis-pytest` job in [`.github/workflows/test.yml`](../.github/workflows/test.yml) uses recursive submodule checkout, `actions/setup-python@v5` with **Python 3.11**, and `actions/setup-node@v4` with **Node 22**. It installs `libbz2-dev` and runs:

```bash
python -m pip install pytest platformio rns==1.5.4 nomadnet==1.4.3
```

It also checks out the pinned microReticulum reference at commit `9dd3fa664792d23d6941985edc70aea05b77dcbc` into `.ci/microReticulum`. Use that reference for the x86 peer build rather than an arbitrary local checkout.

## LVGL and x86 peer gates

`platformio.ini` pins `lvgl/lvgl@8.4.0`. With `PYXIS_PLATFORMIO_BIN` set to the Python 3.11 environment’s `pio`, CI runs:

```bash
python tools/resolve_lvgl.py --root "$PWD"
```

The resolver verifies the LVGL version and stable source-tree digest, applies `patch_lvgl_textarea.py`, and attests the resulting tree. It does not make `.pio` sources editable.

The x86 real-peer gate additionally requires the pinned `.ci/microReticulum` checkout, the built client, Python 3.11 with `rns==1.5.4` and `nomadnet==1.4.3`, and these CI environment variables:

- `PYXIS_PLATFORMIO_BIN` — the Python 3.11 environment’s PlatformIO executable.
- `PYXIS_NOMADNET_X86_CLIENT` — `build/nomadnet-x86-flow/pyxis_nomadnet_x86_flow`.
- `PYXIS_NOMADNET_RNS_PYTHON` — the Python 3.11 executable.
- `PYXIS_NOMADNET_REFERENCE_SOURCE` — the Python 3.11 `site-packages` directory containing the hash-pinned NomadNet 1.4.3 tree.

CI builds the client with:

```bash
cmake -S tests/native/nomadnet_x86_flow \
  -B build/nomadnet-x86-flow \
  -DRNS_SOURCE="$PWD/.ci/microReticulum"
cmake --build build/nomadnet-x86-flow --parallel
```

The real-peer test is `tests/native/test_nomadnet_x86_flow.py`; it requires all three NomadNet environment variables and rejects stale or unattested clients. If those prerequisites are absent, mark the gate skipped rather than substituting a mock. A git reference is also accepted only at the attested NomadNet commit; a package reference must match the pinned 1.4.3 files.

## 2. LXST audio interop tests

Tracked in [tests/interop/](interop/):

- `test_wire_format.py`
- `test_pipeline.py`
- `test_codec_round_trip.py`

These tests require Python LXST, `pycodec2`, NumPy, and RNS/`umsgpack`
(`RNS.vendor.umsgpack`). See [the interop fixtures](interop/conftest.py) for
checkout setup. The `pyxis-pytest` CI job runs only `tests/build_scripts` and
`tests/native`; these interop tests are not claimed as CI-covered.

## 3. microReticulum native tests (PlatformIO)

The `microreticulum-native` job uses Python 3.11, PlatformIO, and `libbz2-dev`.
From `deps/microReticulum/`, use the explicit `native17` `-f` suite filters in
[the workflow](../.github/workflows/test.yml), not the old `native` environment.
PlatformIO and the native dependencies are required; otherwise mark this suite
skipped.

Tracking note: [deps/microReticulum/test/](../deps/microReticulum/test/) also
contains `test_allocator`, `test_generational_set`,
`test_nontransport_path_store`, `test_persistence`, `test_provisioning`,
`test_resource_advertisement`, `test_rns_loopback`, `test_rns_persistence`,
`test_secure_request`, and `test_transport`. Card G recorded local passes for
**10 suites / 117 cases**, but these suites remain outside the workflow's
explicit clean-list pending integration; do not claim they are in CI.

## Adding a native unit test

Use the existing pure-C++ test plus thin pytest wrapper pattern: add `tests/native/test_<thing>.cpp`, include the unit under test and any needed shims, then add `tests/native/test_<thing>.py`. Run only that focused wrapper with:

```bash
python3 -m pytest tests/native/test_<thing>.py -v
```

## Large-file change preference

For future code changes, prefer extracting **one small, tested helper per change** from the large `lib/tdeck_ui/UI/LXMF/UIManager.cpp` and `src/main.cpp` files while preserving the ownership and locking rules above. Do not refactor either file wholesale as part of a documentation change.
