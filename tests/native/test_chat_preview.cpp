#include "ChatPreview.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <string>
#include <vector>

namespace {

using Pyxis::Chat::ChatPreview;
using Pyxis::Chat::MAX_SOURCE_BYTES;
using Pyxis::Chat::TRUNCATION_MARKER_SIZE;
using Pyxis::Chat::makeChatPreview;

std::size_t tests_run = 0;

void fail(const char* expression, int line) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    std::exit(1);
}

#define CHECK(expression) do { if (!(expression)) { fail(#expression, __LINE__); } } while (false)

std::string retained(const ChatPreview& preview) {
    return std::string(preview.data, preview.size);
}

void beginTest() {
    ++tests_run;
}

void checkBounded(const ChatPreview& preview) {
    CHECK(preview.source_size <= MAX_SOURCE_BYTES);
    CHECK(preview.size <= MAX_SOURCE_BYTES + TRUNCATION_MARKER_SIZE);
    CHECK(preview.size == preview.source_size +
          (preview.truncated ? TRUNCATION_MARKER_SIZE : 0));
    CHECK(preview.data[preview.size] == '\0');
}

void testEmpty() {
    beginTest();
    ChatPreview preview;
    makeChatPreview(nullptr, 0, preview);
    CHECK(preview.size == 0);
    CHECK(preview.source_size == 0);
    CHECK(!preview.truncated);
    checkBounded(preview);

    const std::vector<uint8_t> empty;
    const std::vector<uint8_t> original = empty;
    makeChatPreview(empty.data(), empty.size(), preview);
    CHECK(retained(preview).empty());
    CHECK(empty == original);
    checkBounded(preview);
}

void testByteBoundaries() {
    for (std::size_t size : {std::size_t(599), std::size_t(600)}) {
        beginTest();
        std::vector<uint8_t> input(size, 'x');
        const std::vector<uint8_t> original = input;
        ChatPreview preview;
        makeChatPreview(input.data(), input.size(), preview);
        CHECK(!preview.truncated);
        CHECK(preview.source_size == size);
        CHECK(preview.size == size);
        CHECK(retained(preview) == std::string(size, 'x'));
        CHECK(input == original);
        checkBounded(preview);
    }

    beginTest();
    std::vector<uint8_t> input(601, 'x');
    const std::vector<uint8_t> original = input;
    ChatPreview preview;
    makeChatPreview(input.data(), input.size(), preview);
    CHECK(preview.truncated);
    CHECK(preview.source_size == 600);
    CHECK(preview.size == 603);
    CHECK(retained(preview) == std::string(600, 'x') + "...");
    CHECK(input == original);
    checkBounded(preview);
}

void testUtf8Boundaries() {
    beginTest();
    // The cap includes only the first byte of the three-byte euro sign.
    std::vector<uint8_t> input(599, 'a');
    const uint8_t euro[] = {0xe2, 0x82, 0xac};
    input.insert(input.end(), euro, euro + 3);
    input.insert(input.end(), {'t', 'a', 'i', 'l'});
    const std::vector<uint8_t> original = input;
    ChatPreview preview;
    makeChatPreview(input.data(), input.size(), preview);
    CHECK(preview.truncated);
    CHECK(preview.source_size == 599);
    CHECK(retained(preview) == std::string(599, 'a') + "...");
    CHECK(input == original);
    checkBounded(preview);

    beginTest();
    // The cap includes the lead byte and first continuation of the euro sign.
    // Both retained bytes must be removed rather than leaving invalid UTF-8.
    input.assign(598, 'a');
    input.insert(input.end(), euro, euro + 3);
    input.insert(input.end(), {'t', 'a', 'i', 'l'});
    const std::vector<uint8_t> split_original = input;
    makeChatPreview(input.data(), input.size(), preview);
    CHECK(preview.truncated);
    CHECK(preview.source_size == 598);
    CHECK(retained(preview) == std::string(598, 'a') + "...");
    CHECK(input == split_original);
    checkBounded(preview);

    beginTest();
    // MessageStore may already have capped a longer message at 600 bytes.
    // The original 599 ASCII bytes plus euro sign leave only its lead byte
    // in that metadata span; the preview must not retain an incomplete UTF-8
    // sequence even though the helper cannot see the omitted bytes.
    input.assign(599, 'a');
    input.push_back(euro[0]);
    const std::vector<uint8_t> capped_metadata = input;
    makeChatPreview(input.data(), input.size(), preview);
    CHECK(!preview.truncated);
    CHECK(preview.source_size == 599);
    CHECK(preview.size == 599);
    CHECK(retained(preview) == std::string(599, 'a'));
    CHECK(input == capped_metadata);
    checkBounded(preview);

    beginTest();
    // Here the cap ends immediately after a complete euro sign, so it must
    // not back up another character.
    input.assign(597, 'a');
    input.insert(input.end(), euro, euro + 3);
    input.insert(input.end(), {'t', 'a', 'i', 'l'});
    const std::vector<uint8_t> boundary_original = input;
    makeChatPreview(input.data(), input.size(), preview);
    CHECK(preview.truncated);
    CHECK(preview.source_size == 600);
    CHECK(retained(preview) == std::string(597, 'a') +
          std::string(reinterpret_cast<const char*>(euro), 3) + "...");
    CHECK(input == boundary_original);
    checkBounded(preview);
}

void testEmbeddedNul() {
    beginTest();
    const std::vector<uint8_t> short_input = {'a', 0, 'b'};
    const std::vector<uint8_t> original = short_input;
    ChatPreview preview;
    makeChatPreview(short_input.data(), short_input.size(), preview);
    CHECK(!preview.truncated);
    CHECK(preview.size == 3);
    CHECK(retained(preview) == std::string("a\0b", 3));
    CHECK(short_input == original);
    checkBounded(preview);

    beginTest();
    std::vector<uint8_t> long_input(601, 'q');
    long_input[17] = 0;
    const std::vector<uint8_t> long_original = long_input;
    makeChatPreview(long_input.data(), long_input.size(), preview);
    std::string expected(long_input.begin(), long_input.begin() + 600);
    expected += "...";
    CHECK(preview.truncated);
    CHECK(preview.source_size == 600);
    CHECK(retained(preview) == expected);
    CHECK(retained(preview).size() == 603);
    CHECK(long_input == long_original);
    checkBounded(preview);
}

void testVeryLargeInput() {
    beginTest();
    std::vector<uint8_t> input(1024 * 1024, 'z');
    const std::vector<uint8_t> original = input;
    ChatPreview preview;
    makeChatPreview(input.data(), input.size(), preview);
    CHECK(preview.truncated);
    CHECK(preview.source_size == 600);
    CHECK(preview.size == 603);
    CHECK(retained(preview) == std::string(600, 'z') + "...");
    CHECK(input == original);
    checkBounded(preview);
}

void testRepeatedInserts() {
    beginTest();
    std::deque<std::string> retained_messages;
    for (std::size_t i = 0; i < 50; ++i) {
        std::vector<uint8_t> input(10000 + i, static_cast<uint8_t>('a' + i % 26));
        input[i % input.size()] = 0;
        const std::vector<uint8_t> original = input;
        ChatPreview preview;
        makeChatPreview(input.data(), input.size(), preview);
        retained_messages.emplace_back(preview.data, preview.size);
        CHECK(retained_messages.back().size() <= 603);
        CHECK(retained_messages.back() == retained(preview));
        CHECK(input == original);
        checkBounded(preview);
    }
    std::size_t total = 0;
    for (const auto& message : retained_messages) {
        CHECK(message.size() <= 603);
        total += message.size();
    }
    CHECK(total <= retained_messages.size() * 603);
}

}  // namespace

int main() {
    testEmpty();
    testByteBoundaries();
    testUtf8Boundaries();
    testEmbeddedNul();
    testVeryLargeInput();
    testRepeatedInserts();
    std::cout << "chat preview: " << tests_run << " tests passed, 0 failed\n";
    return 0;
}
