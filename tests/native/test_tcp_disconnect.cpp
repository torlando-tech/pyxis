// Native regression for complete TCP frames buffered when EOF is observed.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <stdexcept>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>

#include <microReticulum/Interface.h>
#include <microReticulum/Log.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Type.h>
#include <microReticulum/Utilities/OS.h>
#include "../../src/HDLC.h"

// The production class keeps its socket and frame buffer private. Expose them
// only in this translation unit so the test can reproduce EOF with a socketpair.
#ifdef __clang__
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#include "../../src/TCPClientInterface.h"
#undef private
#include "../../src/TCPClientInterface.cpp"

namespace {

class TestTCPClientInterface : public TCPClientInterface {
public:
    using TCPClientInterface::send_outgoing;
    using RNS::InterfaceImpl::_online;
};

int passed = 0;
int failed = 0;
int incoming_depth = 0;
int max_incoming_depth = 0;
bool send_error_observed = false;
std::vector<uint8_t> received;

void expect(bool condition, const char* name) {
    if (condition) {
        ++passed;
    } else {
        ++failed;
        std::fprintf(stderr, "FAIL: %s\n", name);
    }
}

void expect_later_disconnect(TestTCPClientInterface& client, const char* name) {
    int sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
        std::fprintf(stderr, "later-disconnect socketpair failed\n");
        ++failed;
        return;
    }
    client._socket = sockets[0];
    client._online = true;
    close(sockets[1]);
    RNS::InterfaceImpl::incoming_callback = nullptr;
    client.handle_disconnect();
    expect(client._socket == -1 && !client._online, name);
}

}  // namespace

int main() {
    int sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
        std::fprintf(stderr, "socketpair failed\n");
        return 1;
    }

    TestTCPClientInterface client;
    client._socket = sockets[0];
    client._online = true;
    close(sockets[1]);

    RNS::Bytes wire;
    for (uint8_t i = 0; i < 40; ++i) {
        uint8_t payload[18];
        std::fill(std::begin(payload), std::end(payload), i);
        RNS::Bytes packet(payload, sizeof(payload));
        wire.append(RNS::HDLC::frame(packet));
    }
    // A partial frame may be discarded during disconnect cleanup.
    const uint8_t partial[] = {RNS::HDLC::FLAG, 0x01};
    wire.append(partial, sizeof(partial));
    client._frame_buffer = wire;

    RNS::InterfaceImpl::incoming_callback = [](RNS::InterfaceImpl& base,
                                                const RNS::Bytes& data) {
        auto& client = static_cast<TestTCPClientInterface&>(base);
        ++incoming_depth;
        max_incoming_depth = std::max(max_incoming_depth, incoming_depth);
        received.push_back(data.data()[0]);
        if (received.size() == 33) {
            // The peer is closed, so this send fails and recursively enters
            // handle_disconnect() while the outer drain is in progress.
            uint8_t payload[18] = {};
            RNS::Bytes response(payload, sizeof(payload));
            send_error_observed = !client.send_outgoing(response);
        }
        --incoming_depth;
    };

    client.loop();

    bool ordered = received.size() == 40;
    for (size_t i = 0; ordered && i < received.size(); ++i) {
        ordered = received[i] == i;
    }
    expect(ordered, "all 40 complete frames arrive in order before EOF cleanup");
    expect(send_error_observed, "recursive send error reaches disconnect handling");
    expect(max_incoming_depth == 1, "send-error disconnect does not recursively drain");
    expect(client._frame_buffer.size() == 0, "partial trailing frame is discarded");
    expect(client._socket == -1 && !client._online, "EOF closes the transport");

    RNS::InterfaceImpl::incoming_callback = nullptr;
    client.stop();

    // A send failure during the first normal frame callback must not recursively
    // drain the remaining frames before that callback returns.
    incoming_depth = 0;
    max_incoming_depth = 0;
    send_error_observed = false;
    received.clear();

    int first_frame_sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, first_frame_sockets) != 0) {
        std::fprintf(stderr, "first-frame socketpair failed\n");
        return 1;
    }

    TestTCPClientInterface first_frame_client;
    first_frame_client._socket = first_frame_sockets[0];
    first_frame_client._online = true;
    close(first_frame_sockets[1]);

    RNS::Bytes first_frame_wire;
    for (uint8_t i = 0; i < 3; ++i) {
        uint8_t payload[18];
        std::fill(std::begin(payload), std::end(payload), i);
        RNS::Bytes packet(payload, sizeof(payload));
        first_frame_wire.append(RNS::HDLC::frame(packet));
    }
    first_frame_client._frame_buffer = first_frame_wire;

    RNS::InterfaceImpl::incoming_callback = [](RNS::InterfaceImpl& base,
                                                const RNS::Bytes& data) {
        auto& client = static_cast<TestTCPClientInterface&>(base);
        ++incoming_depth;
        max_incoming_depth = std::max(max_incoming_depth, incoming_depth);
        received.push_back(data.data()[0]);
        if (received.size() == 1) {
            uint8_t payload[18] = {};
            RNS::Bytes response(payload, sizeof(payload));
            send_error_observed = !client.send_outgoing(response);
        }
        --incoming_depth;
    };

    first_frame_client.loop();

    expect(send_error_observed, "first-frame send error reaches disconnect handling");
    expect(max_incoming_depth == 1, "first-frame send error does not recursively drain");
    expect(received.size() == 3, "first-frame send error drains buffered frames");
    expect(first_frame_client._socket == -1 && !first_frame_client._online,
           "first-frame send error closes the transport");

    RNS::InterfaceImpl::incoming_callback = nullptr;
    first_frame_client.stop();

    // A throwing callback during normal frame processing must not leave the
    // callback flag set or bypass transport cleanup.
    int normal_throw_sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, normal_throw_sockets) != 0) {
        std::fprintf(stderr, "normal-throw socketpair failed\n");
        return 1;
    }
    TestTCPClientInterface normal_throw_client;
    normal_throw_client._socket = normal_throw_sockets[0];
    normal_throw_client._online = true;
    close(normal_throw_sockets[1]);

    RNS::Bytes normal_throw_wire;
    for (uint8_t i = 0; i < 2; ++i) {
        uint8_t payload[18] = {};
        payload[0] = i;
        RNS::Bytes packet(payload, sizeof(payload));
        normal_throw_wire.append(RNS::HDLC::frame(packet));
    }
    normal_throw_client._frame_buffer = normal_throw_wire;

    int normal_throw_calls = 0;
    RNS::InterfaceImpl::incoming_callback = [&normal_throw_calls](RNS::InterfaceImpl&, const RNS::Bytes&) {
        ++normal_throw_calls;
        if (normal_throw_calls == 1) {
            throw std::runtime_error("original callback failure");
        }
        throw std::runtime_error("secondary callback failure");
    };
    bool normal_throw_observed = false;
    std::string normal_throw_exception;
    try {
        normal_throw_client.loop();
    } catch (const std::exception& e) {
        normal_throw_observed = true;
        normal_throw_exception = e.what();
    }
    expect(normal_throw_observed, "normal throwing callback reaches the caller");
    expect(normal_throw_exception == "original callback failure",
           "disconnect draining preserves the original callback exception");
    expect(normal_throw_calls == 2, "disconnect draining attempts the secondary callback");
    expect(!normal_throw_client._draining_frames &&
               !normal_throw_client._frame_callback_active &&
               !normal_throw_client._disconnect_pending,
           "normal callback exception restores disconnect flags");
    expect(normal_throw_client._socket == -1 && !normal_throw_client._online &&
               normal_throw_client._frame_buffer.size() == 0,
           "normal callback exception cleans up transport and buffer");
    expect_later_disconnect(normal_throw_client,
                            "normal callback exception does not suppress later disconnect");
    normal_throw_client.stop();

    // The same callback failure while handle_disconnect() is draining must
    // clean up and release both flags before the exception escapes.
    int drain_throw_sockets[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, drain_throw_sockets) != 0) {
        std::fprintf(stderr, "drain-throw socketpair failed\n");
        return 1;
    }
    TestTCPClientInterface drain_throw_client;
    drain_throw_client._socket = drain_throw_sockets[0];
    drain_throw_client._online = true;
    close(drain_throw_sockets[1]);

    RNS::Bytes drain_throw_wire;
    for (uint8_t i = 0; i < 2; ++i) {
        uint8_t payload[18] = {};
        payload[0] = i;
        RNS::Bytes packet(payload, sizeof(payload));
        drain_throw_wire.append(RNS::HDLC::frame(packet));
    }
    drain_throw_client._frame_buffer = drain_throw_wire;

    RNS::InterfaceImpl::incoming_callback = [](RNS::InterfaceImpl&, const RNS::Bytes&) {
        throw std::runtime_error("draining incoming callback failure");
    };
    uint8_t response_payload[18] = {};
    RNS::Bytes response(response_payload, sizeof(response_payload));
    bool drain_send_succeeded = drain_throw_client.send_outgoing(response);
    expect(!drain_send_succeeded, "send-triggered disconnect survives throwing drain callback");
    expect(!drain_throw_client._draining_frames &&
               !drain_throw_client._frame_callback_active &&
               !drain_throw_client._disconnect_pending,
           "disconnect-draining exception restores disconnect flags");
    expect(drain_throw_client._socket == -1 && !drain_throw_client._online &&
               drain_throw_client._frame_buffer.size() == 0,
           "disconnect-draining exception cleans up transport and buffer");
    expect_later_disconnect(drain_throw_client,
                            "disconnect-draining exception does not suppress later disconnect");
    drain_throw_client.stop();

    RNS::InterfaceImpl::incoming_callback = nullptr;
    std::printf("%d passed, %d failed\n", passed, failed);
    return failed == 0 && passed == 19 ? 0 : 1;
}
