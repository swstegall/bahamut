#pragma once

#include "actor/character_persistence.h"
#include "db/database.h"
#include "ipc.h"
#include "ipc/ipc_envelope.h"
#include "protocol/sub_packet.h"
#include "session/medicine_types.h"
#include "session/session_types.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace bahamut::map
{

struct MapSessionPlan
{
    bahamut::ipc::IpcScope                 scope;
    std::vector<bahamut::ipc::IpcEnvelope> scopedBackendSends;
    MapSessionAction                       action              = MapSessionAction::None;
    MapSessionError                        error               = MapSessionError::None;
    MapPersistenceBoundary                 persistenceBoundary = MapPersistenceBoundary::None;
    // Only ApplySessionEnd populates this world-facing confirmation.
    std::optional<bahamut::ipc::SessionEndConfirm> send;
    std::vector<protocol::SubPacket>               clientSends;
    // Delivered only when error is set. A failed plan drops clientSends.
    std::vector<protocol::SubPacket>             failureSends;
    std::vector<bahamut::ipc::AnyMessage>        backendSends;
    std::vector<MapRuntimeIntent>                runtimeIntents;
    std::optional<CharacterCore>                 persistenceCharacter;
    std::optional<std::uint32_t>                 playTimeLastUpdateSeconds;
    CharacterRepositoryError                     characterError = CharacterRepositoryError::None;
    db::DbStatus                                 dbStatus;
    std::uint32_t                                zoneId                                    = 0;
    std::uint32_t                                languageCode                              = 0;
    std::uint64_t                                positionPersistenceRegistrationGeneration = 0;
    std::uint64_t                                persistenceWorldRegistrationGeneration    = 0U;
    std::optional<TonicStatusValidationSnapshot> tonicStatusValidationSnapshot;
    bool                                         preserveCraftingFacilitySupport = false;
    bool                                         preserveWellFed                 = false;

    [[nodiscard]] bool Succeeded() const;
};

} // namespace bahamut::map
