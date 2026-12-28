# Pyxis agent entry point

Read [tests/README.md](tests/README.md) first. It maps each subsystem to its source owner, a focused host test, and the device or prerequisite needed for meaningful validation.

## Shared rules

Follow the [shared invariants](tests/README.md#shared-invariants): the main loop owns router processing and store I/O; disk I/O stays outside the LVGL lock; preserve signature filtering, telemetry-only handling, durable save before chat display, history format, and release exclusion of test hooks. Git dependencies must use full commit SHAs and registry dependencies must retain their recorded version constraints; never track a moving `master`.

## Generated files

Never hand-edit `.pio/` (including resolved sources under `.pio/libdeps/`) or other generated outputs. See [generated files](tests/README.md#generated-and-dependency-owned-files); regenerate through PlatformIO or the owning script instead.

## Large files

Prefer extracting one small, tested helper per change from `lib/tdeck_ui/UI/LXMF/UIManager.cpp` and `src/main.cpp`; do not refactor either file wholesale. This documentation task does not refactor them.
