#ifndef PYXIS_BOUNDED_MSGPACK_H
#define PYXIS_BOUNDED_MSGPACK_H
#include <stddef.h>
#include <stdint.h>

// A non-owning scanner. Never read a length before its header fits, and
// check payload lengths by subtraction so 32-bit size_t cannot wrap.
namespace PyxisWire {
struct Token {
    size_t span = 0;
    size_t children = 0;
    size_t header = 1;
};

inline bool token(const uint8_t* p, size_t left, Token& t) {
    if (!p || !left) return false;
    t = Token{};
    const uint8_t b = p[0];
    size_t bytes = 0;
    unsigned width = 0;
    unsigned members = 0;
    bool extension = false;
    if (b < 0x80 || b >= 0xe0 || b == 0xc0 || b == 0xc2 || b == 0xc3) {
        // Integers encoded in the tag, nil and booleans.
    } else if (b < 0x90) t.children = 2 * (b & 15);
    else if (b < 0xa0) t.children = b & 15;
    else if (b < 0xc0) bytes = b & 31;
    else if (b == 0xc1) return false;
    else if (b <= 0xc9) {
        extension = b >= 0xc7;
        width = 1U << (b - (extension ? 0xc7 : 0xc4));
    } else if (b <= 0xcb) bytes = b == 0xca ? 4 : 8;
    else if (b <= 0xd3) bytes = 1U << ((b - 0xcc) & 3);
    else if (b <= 0xd8) {
        extension = true;
        bytes = 1U << (b - 0xd4);
    } else if (b <= 0xdb) width = 1U << (b - 0xd9);
    else {
        width = b & 1 ? 4 : 2;
        members = b >= 0xde ? 2 : 1;
    }
    t.header = 1 + width + (extension ? 1 : 0);
    if (t.header > left) return false;
    for (unsigned i = 0; i < width; ++i) bytes = (bytes << 8) | p[i + 1];
    if (members) {
        if (bytes > (left - t.header) / members) return false;
        t.children = bytes * members;
        bytes = 0;
    }
    if (bytes > left - t.header) return false;
    t.span = t.header + bytes;
    return true;
}

// Flat indexing matches the dependency's feed() contract, including streams
// of consecutive top-level values. Each container must have all its children.
inline size_t count(const uint8_t* p, size_t n, bool single = false) {
    constexpr size_t limit = 8192;  // at most 32 KiB of offsets on ESP32
    size_t pending = 0, seen = 0;
    while (n) {
        Token t;
        if (seen >= limit || !token(p, n, t)) return 0;
        if (pending) --pending;
        else if (single && seen) return 0;
        if (t.children > limit - pending) return 0;
        pending += t.children;
        p += t.span;
        n -= t.span;
        if (pending > n) return 0;
        ++seen;
    }
    return pending ? 0 : seen;
}

struct Name {
    const char* data = "";
    size_t size = 0;
};

// Legacy names are raw UTF-8. Modern LXMF announces carry the name in
// element zero. Real-world app_data is frequently the packed peer array
// followed by sender-appended trailing bytes (observed live: a complete
// fixarray(4) plus an 18-byte signed tail), so element zero is extracted as
// soon as its framing is complete and everything after it is ignored rather
// than rejecting the whole buffer. Bounds safety is unchanged: token() still
// refuses to read a length before its header fits and checks every payload by
// subtraction, and the name itself stays length- and UTF-8-bounded below.
inline Name displayName(const uint8_t* p, size_t n) {
    if (!p || !n || n > 500) return {};
    if ((p[0] & 0xf0) == 0x90 || ((p[0] == 0xdc || p[0] == 0xdd) &&
        (n < 2 || (p[1] & 0xc0) != 0x80))) {
        Token array, name;
        if (!token(p, n, array) || !array.children) return {};
        p += array.span;
        n -= array.span;
        if (!token(p, n, name)) return {};
        const uint8_t b = p[0];
        if (!((b & 0xe0) == 0xa0 || (b >= 0xc4 && b <= 0xc6) ||
              (b >= 0xd9 && b <= 0xdb))) return {};
        p += name.header;
        n = name.span - name.header;
    }
    // Match MessageStore's 47-byte name field without splitting UTF-8.
    // Invalid text falls back to an existing name or destination hash.
    size_t end = 0;
    for (size_t i = 0; i < n;) {
        const uint8_t b = p[i++];
        if (b < 0x20 || b == 0x7f || (b >= 0x80 && b < 0xc2) || b > 0xf4) return {};
        unsigned extra = b < 0x80 ? 0 : b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3;
        if (extra > n - i) return {};
        if ((b == 0xe0 && p[i] < 0xa0) || (b == 0xed && p[i] >= 0xa0) ||
            (b == 0xf0 && p[i] < 0x90) || (b == 0xf4 && p[i] >= 0x90)) return {};
        for (unsigned j = 0; j < extra; ++j) if ((p[i++] & 0xc0) != 0x80) return {};
        if (i <= 47) end = i;
    }
    Name result;
    result.data = reinterpret_cast<const char*>(p);
    result.size = end;
    return result;
}
}
#endif