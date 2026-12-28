#pragma once

#include "BotTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>

class Player;
class WorldObject;

namespace Playerbot {

class BotAI;

namespace Bridge {
struct Action;
struct Event;
} // namespace Bridge

namespace BridgeHodesExt {

// ---- Localização ptBR e busca de NPC entregador ----
std::string LocalizedQuestTitle(uint32 quest_id);
std::string LocalizedCreatureEntryName(uint32 entry);
std::string LocalizedObjectName(WorldObject const* wo);
std::string FirstQuestEnderName(uint32 quest_id);
bool FindNearestQuestEnderSpawn(Player const* bot, uint32 quest_id,
                                float& out_x, float& out_y, float& out_z,
                                std::string& out_name);

// ---- Ring buffer leve de chat recente (por escopo de canal) ----
std::string TruncateUtf8(std::string const& s, std::size_t max_bytes);
std::string ScopeKeyFor(Player const* bot, std::string const& channel);
void NoteRecentChat(std::string const& scope_key, std::string const& who,
                    std::string const& text, uint32 now_ms);
std::string BuildRecentChatJson(std::string const& scope_key, uint32 now_ms,
                                std::string const& exclude_who,
                                std::string const& exclude_text);

// ---- Campos extras do FillBot (account_kind, vitais, party_mode, quests ptBR) ----
void FillBotExtras(Bridge::Event& e, Player* p, uint32& quest_id);

// ---- AudienceGate ----
bool HasRealPlayerWithin(Player const* bot, float range);
Player* FindNearestRealPlayer(Player const* bot, float range);
bool HasRealChannelListener(uint32 team, uint8 channel_id, uint32 zone_id);

// ---- Helpers de ações Hodes Anima ----
void StartManualTravel(Player* bot, Player* speaker, BotAI* ai,
                       uint32 dest_map, float x, float y, float z, bool no_wait);
bool TryLongDistanceFollow(Player* bot, Player* who, BotAI* ai,
                           std::string& detail, bool& out_clear_leash);
std::string RunPartyFree(Player* bot, BotAI* ai, std::string& detail, bool& out_clear_leash);
std::string RunPartyOrbit(Player* bot, BotAI* ai, std::string& detail, bool& out_clear_leash);
std::string RunTravelTo(Player* bot, Player* speaker, BotAI* ai,
                        Bridge::Action const& a, Player* target_who,
                        std::string const& target_missing_err,
                        bool found_local_place, float lx, float ly, float lz,
                        std::string const& local_where,
                        std::string& detail, bool& out_clear_leash);
bool TryTurnInWalk(BotId id, Player* bot, Player* speaker, BotAI* ai,
                   uint32 quest_id, uint32 now_ms,
                   std::string& detail, bool& out_clear_leash);
std::string CheckInviteGroup(Player* bot, Player* speaker, std::string& detail);

} // namespace BridgeHodesExt
} // namespace Playerbot
