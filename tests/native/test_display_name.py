"""Host coverage of the no-allocation name reader used during startup."""
from pathlib import Path
from native_test import compile_and_run


def test_saved_announce_names(tmp_path):
    test = tmp_path / "names.cpp"
    test.write_text(r"""
#include "BoundedMsgPack.h"
#include <cassert>
#include <string>
#include <vector>
using namespace PyxisWire;

static std::string name(const std::vector<uint8_t>& data) {
    auto result = displayName(data.data(), data.size());
    return std::string(result.data, result.size);
}
int main() {
    assert(name({}).empty());
    assert(name({'a','b'}) == "ab");
    assert(name({0x92,0xc4,2,'a','b',0xc0}) == "ab");
    assert(name({0xdc,0,1,0xd9,1,'b'}) == "b");
    assert(name({0x91,0xa1,'c'}) == "c");
    assert(name({0x91,0xc0}).empty());
    assert(name({0x91,0xc6,0xff,0xff,0xff,0xff}).empty());
    assert(name({0x91,0xc1}).empty());
    assert(name({0x91,0xc4,0}).empty());
    // Element zero is resolved as soon as its framing is intact; a truncated
    // array that still carries a complete element zero yields that name.
    assert(name({0x92,0xa1,'x'}) == "x");
    // Regression (live capture shape): a complete array followed by a sender
    // tail (here the reserved 0xc1 byte) must still resolve element zero.
    assert(name({0x91,0xa1,'x',0xc1}) == "x");
    assert(name({'a',0,'b'}).empty());
    assert(name({0xed,0xa0,0x80}).empty());
    assert(name({0xf4,0x90,0x80,0x80}).empty());
    std::vector<uint8_t> data(46,'x');
    data.insert(data.end(),{0xe2,0x82,0xac});
    assert(name(data).size() == 46);
    std::vector<uint8_t> a47(47,'a'), a48(48,'a');
    assert(name(a47) == std::string(47,'a'));  // exactly at cap: kept whole
    assert(name(a48) == std::string(47,'a'));  // over cap: truncated to 47
    const std::vector<uint8_t> announce{0x93,0xc5,0,2,'a','b',0xc0,0x81,1,0x92,2,3};
    // Element 0 is bin16 "ab": its header (3 bytes) + 2-byte payload complete at
    // byte 6. displayName yields the name once that framing is present and
    // ignores everything after it, so longer prefixes keep resolving "ab".
    for (size_t n=0; n<6; ++n)
        assert(displayName(announce.data(),n).size == 0);
    for (size_t n=6; n<=announce.size(); ++n)
        assert(displayName(announce.data(),n).size == 2);
    assert(name(announce)=="ab");
    // Full live-capture regression: complete fixarray(4) peer array ["C2D",nil,
    // [0],nil] plus the real 18-byte sender tail must resolve element zero.
    assert(name({0x94,0xc4,3,'C','2','D',0xc0,0x91,0x00,0xc0,
                 0xc1,0x00,0x6d,0xf6,0xa5,0x04,0x01,0x8e,0x67,0x43,0x97,
                 0x74,0x7d,0x97,0x86,0xaa,0x80,0x0c}) == "C2D");
    std::vector<uint8_t> many(8193,0);
    assert(count(many.data(),8192)==8192);
    assert(!count(many.data(),8193));
    for (unsigned i=0; i<65536; ++i) {
        uint8_t buf[] = {uint8_t(i >> 8), uint8_t(i)};
        for (size_t n=0; n<=2; ++n) {
            assert(displayName(buf,n).size <= n);
            assert(count(buf,n) <= n);
        }
    }
}
""")
    compile_and_run(tmp_path, name="names", sources=[test],
                    include_dirs=[Path(__file__).resolve().parents[2] / "lib/tdeck_ui/UI/LXMF"], sanitize=True)