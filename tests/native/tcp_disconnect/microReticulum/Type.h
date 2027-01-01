#pragma once

#include <cstddef>
#include <cstdint>

namespace RNS {
namespace Type {
namespace Reticulum {
constexpr size_t HEADER_MINSIZE = 18;
}  // namespace Reticulum
namespace Packet {
constexpr uint8_t LINKREQUEST = 0x00;
constexpr uint8_t LRPROOF = 0x01;
}  // namespace Packet
}  // namespace Type
}  // namespace RNS
