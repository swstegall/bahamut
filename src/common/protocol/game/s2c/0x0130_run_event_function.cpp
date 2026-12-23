#include "protocol/game/s2c/0x0130_run_event_function.h"

#include "protocol/byte_buffer.h"
#include "protocol/game/support/lua_params.h"
#include "protocol/game/support/make_packet.h"
#include "protocol/game/support/wire_util.h"
#include "protocol/opcodes.h"

#include <utility>

namespace bahamut::protocol::map
{

namespace support = bahamut::protocol::game::support;

using support::CanWriteAt;
using support::MakeMapServerPacket;
using support::WriteNullTerminatedAsciiAt;
using support::WriteUInt32At;
using support::WriteUInt8At;

namespace
{

inline constexpr std::size_t kEventFixedStringFieldSize          = 0x20;
inline constexpr std::size_t kRunEventFunctionEventNameOffset    = 0x09;
inline constexpr std::size_t kRunEventFunctionFunctionNameOffset = 0x29;
inline constexpr std::size_t kRunEventFunctionLuaParamsOffset    = 0x49;
// xivl-decomp:docs/net/tagged-parameter-stream.md, 0x0130: the client keeps
// 0x40 stream bytes, so only END may fall past them.
inline constexpr std::size_t kRunEventFunctionLuaRecordsMaxBytes = 0x40;

[[nodiscard]] bool WriteLuaParamsAt(
    std::vector<std::uint8_t>&    payload,
    std::size_t                   offset,
    std::span<const std::uint8_t> encodedLuaParams)
{
    const bool hasTerminator =
        !encodedLuaParams.empty() && encodedLuaParams.back() == support::LUA_PARAM_END;
    const std::size_t requiredSize = encodedLuaParams.size() + (hasTerminator ? 0 : 1);
    if (requiredSize - 1 > kRunEventFunctionLuaRecordsMaxBytes || !CanWriteAt(payload, offset, requiredSize))
    {
        return false;
    }

    for (std::size_t index = 0; index < encodedLuaParams.size(); ++index)
    {
        payload[offset + index] = encodedLuaParams[index];
    }

    if (!hasTerminator)
    {
        payload[offset + encodedLuaParams.size()] = support::LUA_PARAM_END;
    }

    return true;
}

} // namespace

std::optional<SubPacket> BuildRunEventFunctionPacket(
    std::uint32_t                 triggerActorId,
    std::uint32_t                 ownerActorId,
    std::string_view              eventName,
    std::uint8_t                  eventType,
    std::string_view              functionName,
    std::span<const std::uint8_t> encodedLuaParams,
    std::uint32_t                 timestamp)
{
    std::vector<std::uint8_t> payload(kRunEventFunctionPayloadSize, 0);
    if (!WriteUInt32At(payload, 0x00, triggerActorId) || !WriteUInt32At(payload, 0x04, ownerActorId) || !WriteUInt8At(payload, 0x08, eventType) || !WriteNullTerminatedAsciiAt(payload, kRunEventFunctionEventNameOffset, kEventFixedStringFieldSize, eventName) || !WriteNullTerminatedAsciiAt(payload, kRunEventFunctionFunctionNameOffset, kEventFixedStringFieldSize, functionName) || !WriteLuaParamsAt(payload, kRunEventFunctionLuaParamsOffset, encodedLuaParams))
    {
        return std::nullopt;
    }

    return MakeMapServerPacket(
        MapServerOpcode::RunEventFunction,
        triggerActorId,
        std::move(payload),
        timestamp);
}

} // namespace bahamut::protocol::map
