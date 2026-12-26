"""Host coverage for the bounded MsgPack feed() that patch_msgpack.py injects.

test_display_name.py exercises PyxisWire::displayName()/count() directly, but
every production MsgPack caller goes through Unpacker::feed(), which
patch_msgpack.py rewrites at build time. These tests close that gap the way
test_patch_nimble.py does for the other pre-build scripts: exec patch_msgpack.py
against a fixture MsgPack tree, then compile the patched Unpacker and drive the
real feed() with valid, malformed, and reuse-after-rejection input. The patch is
applied twice to prove it is idempotent.

The fixture Unpacker.h mirrors the upstream interface patch_msgpack.py targets
(private `uint8_t* raw_data`, the `feed(const uint8_t*, const size_t)` signature,
the `template <typename First, typename... Rest>` anchor, and the
`i += getElementSize(indices.size() - 1)` drift sentinel) so the rewrite is
exercised against a faithful shape. MsgPack is a PlatformIO lib_dep that is not
checked in and is absent from the pytest CI job, so the tree is synthesized here
rather than fetched — the test stays hermetic and runs anywhere pytest runs.
"""
import io
import shutil
import sys
from contextlib import redirect_stdout
from pathlib import Path

from native_test import compile_and_run

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
# patch_msgpack.py imports its sibling _build_helpers from the repo root.
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

PATCH_SCRIPT = REPO_ROOT / "patch_msgpack.py"
BOUNDED_MSGPACK = REPO_ROOT / "lib" / "tdeck_ui" / "UI" / "LXMF" / "BoundedMsgPack.h"

# Upstream-shaped Unpacker.h: private raw_data, the feed() signature and
# deserialize anchor patch_msgpack.py keys on, and the getElementSize drift
# sentinel inside the (unbounded) feed body the patch replaces.
FIXTURE_UNPACKER = """#pragma once
#ifndef PYXIS_TEST_MSGPACK_UNPACKER_H
#define PYXIS_TEST_MSGPACK_UNPACKER_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "Types.h"

namespace arduino {
namespace msgpack {

    class Unpacker {
        uint8_t* raw_data {nullptr};
        std::vector<size_t> indices;
        size_t curr_index {0};
        bool b_size_matched {false};
        bool b_decode_success {false};

    public:
        bool feed(const uint8_t* data, const size_t size) {
            clear();
            // Simplified stand-in for the upstream unbounded loop; the pyxis
            // patch replaces this whole body. The getElementSize sentinel is
            // the drift guard it checks before rewriting.
            size_t i = 0;
            for (size_t pos = 0; pos < size; ++pos) {
                indices.emplace_back(pos);
                i += getElementSize(indices.size() - 1);
            }
            raw_data = const_cast<uint8_t*>(data);
            b_size_matched = true;
            return true;
        }

        template <typename First, typename... Rest>
        bool deserialize(First&, Rest&&...) {
            return false;
        }

    private:
        void clear() {
            indices.clear();
            curr_index = 0;
            b_size_matched = false;
            b_decode_success = false;
            raw_data = nullptr;
        }
    };
}
}
#endif
"""

# Minimal stand-in for MsgPack Types.h; the fixture Unpacker uses std containers
# directly, so nothing else is needed for the host compile.
FIXTURE_TYPES = """#pragma once
// Minimal stand-in for the MsgPack Types.h header (host test fixture).
"""


class MockEnv:
    """Stand-in for PlatformIO's `env`; patch_msgpack.py uses .get() and []."""

    def __init__(self, project_dir, pioenv="native-host"):
        self._project_dir = str(project_dir)
        self._pioenv = pioenv

    def get(self, key, default=None):
        if key == "PROJECT_DIR":
            return self._project_dir
        if key == "PIOENV":
            return self._pioenv
        return default

    def __getitem__(self, key):
        if key == "PROJECT_DIR":
            return self._project_dir
        raise KeyError(key)


def _exec_patch_script(project_dir):
    """Run patch_msgpack.py with `env` shimmed to point at `project_dir`.

    PlatformIO injects `Import` as a builtin in pre-build scripts; the script
    calls `Import("env")` to pull `env` into globals. We provide `env` directly
    via the namespace, so the Import call is neutralized (same approach as
    test_patch_nimble.py). Returns (stdout, libdeps_dir).
    """
    src = PATCH_SCRIPT.read_text().replace('Import("env")', "")
    namespace = {
        "__name__": "patch_msgpack_under_test",
        "__file__": str(PATCH_SCRIPT),
        "env": MockEnv(project_dir),
    }
    buf = io.StringIO()
    with redirect_stdout(buf):
        exec(src, namespace)
    libdeps = Path(namespace["MSGPACK_BASE"])
    return buf.getvalue(), libdeps


def _fixture_tree(tmp_path):
    """Build a fake MsgPack libdeps tree + the BoundedMsgPack.h source under
    tmp_path, mirroring the layout patch_msgpack.py expects."""
    msgpack_dir = tmp_path / ".pio" / "libdeps" / "native-host" / "MsgPack" / "MsgPack"
    msgpack_dir.mkdir(parents=True)
    (msgpack_dir / "Unpacker.h").write_text(FIXTURE_UNPACKER)
    (msgpack_dir / "Types.h").write_text(FIXTURE_TYPES)
    src_dir = tmp_path / "lib" / "tdeck_ui" / "UI" / "LXMF"
    src_dir.mkdir(parents=True)
    shutil.copy(BOUNDED_MSGPACK, src_dir / BOUNDED_MSGPACK.name)
    return msgpack_dir


def _feed_test_source(msgpack_dir):
    """C++ harness driving the patched Unpacker::feed() through valid, rejected,
    and reuse-after-rejection cases. Placed next to Unpacker.h so its quoted
    includes (BoundedMsgPack.h, Types.h) resolve."""
    src = msgpack_dir / "feed_patch_test.cpp"
    src.write_text(r"""
#include "Unpacker.h"

#include <cassert>
#include <cstddef>
#include <cstdint>

using arduino::msgpack::Unpacker;

int main() {
    Unpacker u;

    // Valid: single positive fixint. One top-level token at offset 0.
    {
        const uint8_t ok[] = {0x2a};
        assert(u.feed(ok, sizeof(ok)));
        assert(u.b_size_matched);
        assert(u.indices.size() == 1);
        assert(u.indices[0] == 0);
        assert(u.raw_data == ok);
    }

    // Valid: fixstr "abc" — one token spanning the whole buffer.
    {
        const uint8_t ok[] = {0xa3, 'a', 'b', 'c'};
        assert(u.feed(ok, sizeof(ok)));
        assert(u.indices.size() == 1);
        assert(u.indices[0] == 0);
    }

    // Valid: two consecutive top-level values produce two indices.
    {
        const uint8_t ok[] = {0x2a, 0x2b};
        assert(u.feed(ok, sizeof(ok)));
        assert(u.indices.size() == 2);
        assert(u.indices[0] == 0);
        assert(u.indices[1] == 1);
    }

    // Rejected: truncated fixstr — header claims 3 bytes, only 1 present.
    {
        const uint8_t bad[] = {0xa3, 'a'};
        assert(!u.feed(bad, sizeof(bad)));
        assert(!u.b_size_matched);
        assert(u.indices.empty());
        assert(u.raw_data == nullptr);
    }

    // Rejected: reserved byte 0xc1.
    {
        const uint8_t bad[] = {0xc1};
        assert(!u.feed(bad, sizeof(bad)));
        assert(u.indices.empty());
        assert(!u.b_size_matched);
    }

    // Rejected: container header longer than the remaining buffer.
    {
        const uint8_t bad[] = {0xdc, 0x00, 0x10};  // array(16) with no elements
        assert(!u.feed(bad, sizeof(bad)));
        assert(u.indices.empty());
    }

    // Reuse after rejection: a failed feed must leave no stale state, and the
    // next valid feed must succeed with correct indices.
    {
        const uint8_t bad[] = {0xc1};
        assert(!u.feed(bad, sizeof(bad)));
        const uint8_t ok[] = {0x2a, 0x2b, 0x2c};
        assert(u.feed(ok, sizeof(ok)));
        assert(u.indices.size() == 3);
        assert(u.indices[0] == 0);
        assert(u.indices[1] == 1);
        assert(u.indices[2] == 2);
        assert(u.b_size_matched);
        assert(u.raw_data == ok);
    }

    // Reuse after rejection with containers: a truncated array then a valid map.
    {
        const uint8_t bad[] = {0x92, 0x01};         // array(2) with one element
        assert(!u.feed(bad, sizeof(bad)));
        const uint8_t ok[] = {0x81, 0x01, 0x02};    // map(1): {1: 2}
        assert(u.feed(ok, sizeof(ok)));
        // feed() indexes every top-level token: map header + key + value.
        assert(u.indices.size() == 3);
        assert(u.indices[0] == 0);
        assert(u.indices[1] == 1);
        assert(u.indices[2] == 2);
    }

    return 0;
}
""")
    return src


def test_patch_applies_then_is_idempotent(tmp_path):
    """First run rewrites feed(); second run is a byte-for-byte no-op."""
    msgpack_dir = _fixture_tree(tmp_path)
    unpacker = msgpack_dir / "Unpacker.h"

    _exec_patch_script(tmp_path)
    patched_once = unpacker.read_text()

    # The rewrite landed: bounded feed body, injected includes, copied scanner.
    assert "PyxisWire::count(data, size)" in patched_once
    assert '#include "BoundedMsgPack.h"' in patched_once
    assert '#include <new>' in patched_once
    assert "i += getElementSize(indices.size() - 1)" not in patched_once
    assert (msgpack_dir / "BoundedMsgPack.h").read_bytes() == BOUNDED_MSGPACK.read_bytes()

    _exec_patch_script(tmp_path)
    assert unpacker.read_text() == patched_once, "second patch run must be a no-op"


def test_patched_feed_accepts_rejects_and_recovers(tmp_path):
    """Compile the patched Unpacker and drive feed() through the wire contract."""
    msgpack_dir = _fixture_tree(tmp_path)
    _exec_patch_script(tmp_path)
    source = _feed_test_source(msgpack_dir)

    compile_and_run(
        tmp_path,
        name="feed_patch_test",
        sources=[source],
        include_dirs=[msgpack_dir],
        sanitize=True,
    )