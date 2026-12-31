#include "ReadAcknowledgement.h"

#include <cstdint>
#include <iostream>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::cerr << "line " << line << ": check failed: " << expression << '\n';
        ++failures;
    }
}

#define CHECK(expression) check((expression), #expression, __LINE__)

}  // namespace

int main() {
    const uint8_t peer_data[] = {1};
    const uint8_t first_data[] = {2};
    const uint8_t newer_data[] = {3};
    const RNS::Bytes peer(peer_data, sizeof(peer_data));
    const RNS::Bytes first(first_data, sizeof(first_data));
    const RNS::Bytes newer(newer_data, sizeof(newer_data));
    const UI::LXMF::ReadAcknowledgement request{peer, first};

    CHECK(UI::LXMF::read_acknowledgement_is_current(first, request));
    CHECK(!UI::LXMF::read_acknowledgement_is_current(newer, request));

    const UI::LXMF::ReadAcknowledgement empty{peer, RNS::Bytes()};
    CHECK(!UI::LXMF::read_acknowledgement_is_current(first, empty));

    struct Metadata {
        bool valid;
        bool incoming;
    };
    const std::vector<RNS::Bytes> messages{first, newer};
    int metadata_reads = 0;
    auto outgoing = [&](const RNS::Bytes&) {
        ++metadata_reads;
        return Metadata{true, false};
    };
    CHECK(UI::LXMF::read_acknowledgement_allows_commit(request, messages, outgoing));
    CHECK(metadata_reads == 1);

    auto incoming = [&](const RNS::Bytes&) {
        return Metadata{true, true};
    };
    CHECK(!UI::LXMF::read_acknowledgement_allows_commit(request, messages, incoming));

    auto invalid = [&](const RNS::Bytes&) {
        return Metadata{false, false};
    };
    CHECK(!UI::LXMF::read_acknowledgement_allows_commit(request, messages, invalid));

    const std::vector<RNS::Bytes> missing_boundary{newer};
    CHECK(!UI::LXMF::read_acknowledgement_allows_commit(request, missing_boundary, outgoing));
    const std::vector<RNS::Bytes> no_newer_messages{first};
    CHECK(UI::LXMF::read_acknowledgement_allows_commit(request, no_newer_messages, outgoing));
    CHECK(!UI::LXMF::read_acknowledgement_allows_commit(empty, messages, outgoing));

    if (failures == 0) {
        std::cout << "read acknowledgement: 0 failed\n";
    }
    return failures == 0 ? 0 : 1;
}
