#ifndef PYXIS_CHAT_PREVIEW_H
#define PYXIS_CHAT_PREVIEW_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace Pyxis {
namespace Chat {

static const size_t MAX_SOURCE_BYTES = 600;
static const size_t TRUNCATION_MARKER_SIZE = 3;
static const char TRUNCATION_MARKER[] = "...";

// Fixed storage keeps every retained preview bounded, including when the
// source contains embedded NUL bytes. source_size excludes the marker.
struct ChatPreview {
    char data[MAX_SOURCE_BYTES + TRUNCATION_MARKER_SIZE + 1];
    size_t size;
    size_t source_size;
    bool truncated;

    ChatPreview() : size(0), source_size(0), truncated(false) {
        data[0] = '\0';
    }
};

// Copy only the display prefix from a byte span. A cap that lands inside a
// UTF-8 sequence backs up to its leading byte; an exact 600-byte span is not
// considered truncated merely because metadata may use the same cap.
inline void makeChatPreview(const uint8_t* data, size_t size, ChatPreview& preview) {
    preview.size = 0;
    preview.source_size = 0;
    preview.truncated = false;
    preview.data[0] = '\0';
    if (!data || size == 0) {
        return;
    }

    const bool truncated = size > MAX_SOURCE_BYTES;
    size_t source_size = truncated ? MAX_SOURCE_BYTES : size;
    if (truncated && (data[source_size] & 0xc0) == 0x80) {
        // The first omitted byte is a continuation, so the prefix ends in
        // the middle of a code point. Remove its continuations and lead.
        while (source_size > 0 && (data[source_size - 1] & 0xc0) == 0x80) {
            --source_size;
        }
        if (source_size > 0) {
            --source_size;
        }
    }

    if (source_size > 0) {
        memcpy(preview.data, data, source_size);
    }
    preview.source_size = source_size;
    preview.size = source_size;
    if (truncated) {
        memcpy(preview.data + preview.size, TRUNCATION_MARKER, TRUNCATION_MARKER_SIZE);
        preview.size += TRUNCATION_MARKER_SIZE;
    }
    preview.data[preview.size] = '\0';
    preview.truncated = truncated;
}

}  // namespace Chat
}  // namespace Pyxis

#endif  // PYXIS_CHAT_PREVIEW_H
