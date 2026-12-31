#include "ReadAcknowledgement.h"

#include <cstdint>
#include <iostream>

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

    if (failures == 0) {
        std::cout << "read acknowledgement: 0 failed\n";
    }
    return failures == 0 ? 0 : 1;
}
