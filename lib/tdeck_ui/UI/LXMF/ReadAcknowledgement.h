#ifndef PYXIS_READ_ACKNOWLEDGEMENT_H
#define PYXIS_READ_ACKNOWLEDGEMENT_H

#include <microReticulum/Bytes.h>

#include <cstddef>
#include <vector>

namespace UI {
namespace LXMF {

// Identifies the exact rendered tail covered by a read request. The peer hash
// alone is insufficient: a newer arrival may arrive before the deferred store
// commit, and must remain unread.
struct ReadAcknowledgement {
    RNS::Bytes peer_hash;
    RNS::Bytes message_hash;
};

inline bool read_acknowledgement_is_current(
    const RNS::Bytes& current_tail,
    const ReadAcknowledgement& acknowledgement) {
    return acknowledgement.message_hash.size() != 0 &&
           current_tail == acknowledgement.message_hash;
}

// Validate the acknowledged boundary against the current conversation index.
// Newer outgoing rows are safe; newer incoming or unreadable rows are not.
// MetadataReader returns an object with valid and incoming fields.
template <typename MetadataReader>
inline bool read_acknowledgement_allows_commit(
    const ReadAcknowledgement& acknowledgement,
    const std::vector<RNS::Bytes>& conversation_messages,
    MetadataReader&& read_metadata) {
    if (acknowledgement.message_hash.size() == 0) {
        return false;
    }
    size_t boundary = conversation_messages.size();
    for (size_t i = 0; i < conversation_messages.size(); ++i) {
        if (conversation_messages[i] == acknowledgement.message_hash) {
            boundary = i;
            break;
        }
    }
    if (boundary == conversation_messages.size()) {
        return false;
    }
    for (size_t i = boundary + 1; i < conversation_messages.size(); ++i) {
        const auto metadata = read_metadata(conversation_messages[i]);
        if (!metadata.valid || metadata.incoming) {
            return false;
        }
    }
    return true;
}

}  // namespace LXMF
}  // namespace UI

#endif  // PYXIS_READ_ACKNOWLEDGEMENT_H
