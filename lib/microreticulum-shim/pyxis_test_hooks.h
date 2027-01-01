// pyxis_test_hooks.h
//
// Header for the test-hook helpers defined in main.cpp under
// `-DPYXIS_TEST_HOOKS`. Declared at global scope (no namespace) so any
// translation unit can call them without ADL surprises.
//
// The implementations retain only fixed-size payload metadata and stage
// samples so the harness on the Mac can poll T:RX/T:LOOP without retaining
// test bodies. Without PYXIS_TEST_HOOKS these are not declared.

#pragma once

#ifdef PYXIS_TEST_HOOKS

#include <LXMF/LXMessage.h>
#include <cstdint>

// Values are bit positions in the receive record's stage mask.
enum PyxisTestHookStage : uint8_t {
    PYXIS_TEST_STAGE_CALLBACK_ENTRY = 0,
    PYXIS_TEST_STAGE_RECEIVED,
    PYXIS_TEST_STAGE_TELEMETRY_ONLY,
    PYXIS_TEST_STAGE_SAVE_FAILED,
    PYXIS_TEST_STAGE_SAVED,
    PYXIS_TEST_STAGE_RENDERED,
    PYXIS_TEST_STAGE_SAVE_BEGIN,
    PYXIS_TEST_STAGE_SAVE_END,
};

// Begin at callback entry, before signature filtering. The returned sequence
// links all later stage updates to one bounded receive record.
uint32_t pyxis_test_hook_begin_rx(const ::LXMF::LXMessage& msg);
// Finish the callback and record its elapsed duration.
void pyxis_test_hook_end_rx(uint32_t sequence);
// Record the received stage for the callback that began most recently.
void pyxis_test_hook_record_rx(const ::LXMF::LXMessage& msg);
void pyxis_test_hook_record_stage(uint32_t sequence, PyxisTestHookStage stage,
                                  uint32_t elapsed_ms);
void pyxis_test_hook_record_loop(uint8_t step, uint32_t elapsed_ms);

#endif
