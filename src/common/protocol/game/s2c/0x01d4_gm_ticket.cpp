#include "protocol/game/s2c/0x01d4_gm_ticket.h"

#include "protocol/byte_buffer.h"
#include "protocol/game/support/make_packet.h"
#include "protocol/game/support/wire_util.h"
#include "protocol/opcodes.h"

namespace bahamut::protocol::map
{

namespace support = bahamut::protocol::game::support;

using support::MakeMapServerPacket;
using support::PadPayload;
using support::Utf8Truncated;
using support::WriteAsciiLimited;

std::optional<SubPacket> BuildGMTicketPacket(
    std::uint32_t    sourceActorId,
    std::string_view titleText,
    std::string_view bodyText,
    std::uint32_t    timestamp)
{
    // The client copies both fields whole, so each keeps a NUL inside its width.
    ByteWriter payload(kGmTicketPayloadSize);
    if (!WriteAsciiLimited(payload, Utf8Truncated(titleText, kGmTicketTitleSize - 1), kGmTicketTitleSize))
    {
        return std::nullopt;
    }

    while (payload.Size() < kGmTicketBodyOffset)
    {
        if (!payload.WriteUInt8(0))
        {
            return std::nullopt;
        }
    }

    if (!WriteAsciiLimited(payload, Utf8Truncated(bodyText, kGmTicketBodySize - 1), kGmTicketBodySize))
    {
        return std::nullopt;
    }

    return MakeMapServerPacket(MapServerOpcode::GMTicket,
                               sourceActorId,
                               PadPayload(payload),
                               timestamp);
}

} // namespace bahamut::protocol::map
