#pragma once

#include "protocol/sub_packet.h"

#include <cstdint>
#include <span>
#include <vector>

namespace bahamut::map
{

struct ActionResult;
struct BattleCommandSpec;
struct MapSession;
class BattleCommandRegistry;
class MapRuntime;

// The client scales a next command's MP and TP by (1 - costBonusRate).
void AppendComboProperties(
    std::uint32_t actorId, std::uint32_t first, std::uint32_t second, std::vector<protocol::SubPacket>& sends, float costBonusRate = 0.0F);
// Only a weaponskill or ranged follow-up is discounted; a spell pays in full.
[[nodiscard]] float ComboCostBonusRate(const BattleCommandRegistry& registry, std::uint32_t first, std::uint32_t second);
void                ClearNativeCombo(MapRuntime& runtime, MapSession& session, std::vector<protocol::SubPacket>& sends);
void                MarkNativeComboHit(
    const BattleCommandRegistry& registry, const MapSession& session, const BattleCommandSpec& spec, bool isCombo, std::span<ActionResult> rows);

} // namespace bahamut::map
