#ifndef PYXIS_READ_ACKNOWLEDGEMENT_H
#define PYXIS_READ_ACKNOWLEDGEMENT_H

#include <microReticulum/Bytes.h>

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

}  // namespace LXMF
}  // namespace UI

#endif  // PYXIS_READ_ACKNOWLEDGEMENT_H
