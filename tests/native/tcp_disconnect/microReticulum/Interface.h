#pragma once

#include <microReticulum/Bytes.h>

#include <cstdint>
#include <functional>
#include <string>

namespace RNS {

class InterfaceImpl {
public:
    using IncomingCallback = std::function<void(InterfaceImpl&, const Bytes&)>;
    inline static IncomingCallback incoming_callback;

    explicit InterfaceImpl(const char* name) : _name(name ? name : "") {}
    virtual ~InterfaceImpl() = default;

    virtual bool start() { return true; }
    virtual void stop() {}
    virtual void loop() {}
    virtual bool send_outgoing(const Bytes&) { return true; }

    void handle_incoming(const Bytes& data) {
        if (incoming_callback) incoming_callback(*this, data);
    }
    void handle_outgoing(const Bytes&) {}

protected:
    bool _IN = false;
    bool _OUT = false;
    bool _online = false;
    uint32_t _bitrate = 0;
    size_t _HW_MTU = 0;
    std::string _name;
};

}  // namespace RNS
