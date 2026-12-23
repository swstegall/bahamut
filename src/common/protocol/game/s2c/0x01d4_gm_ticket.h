#pragma once

#include "protocol/sub_packet.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace bahamut::protocol::map
{

inline constexpr std::size_t kGmTicketPayloadSize = 0x880;
inline constexpr std::size_t kGmTicketTitleSize   = 0x80;
inline constexpr std::size_t kGmTicketBodyOffset  = 0x80;
inline constexpr std::size_t kGmTicketBodySize =
    kGmTicketPayloadSize - kGmTicketBodyOffset;

[[nodiscard]] std::optional<SubPacket> BuildGMTicketPacket(
    std::uint32_t    sourceActorId,
    std::string_view titleText,
    std::string_view bodyText,
    std::uint32_t    timestamp = 0);

} // namespace bahamut::protocol::map
