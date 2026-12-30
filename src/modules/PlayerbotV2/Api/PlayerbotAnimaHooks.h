// PlayerbotAnimaHooks.h
//
// Decoupled C++ hook surface for the optional HodesAnima module (ADR-013 / ADR-014A).
// Contains NO Python or gRPC headers so PlayerbotV2 stays completely independent
// of any scripting/transport dependency. When HodesAnima is disabled or not
// compiled, hooks remain null and every call site is a single atomic load.

#pragma once

#include "Define.h"
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Playerbot::AnimaHooks {

enum class DecisionKind : uint8
{
    Default = 0,
    Allow   = 1,
    Deny    = 2,
    Skip    = 3,
    Intent  = 4,
    Policy  = 5,
};

enum CapabilityBits : uint32
{
    Cap_None          = 0u,
    Cap_CombatMetrics = 1u << 0,
    Cap_Quests        = 1u << 1,
    Cap_Inventory     = 1u << 2,
    Cap_NearbyUnits   = 1u << 3,
    Cap_NearbyObjects = 1u << 4,
    Cap_Buffs         = 1u << 5,
};

struct ActionEffectData
{
    std::string kind;
    std::string str1;
    std::string str2;
    std::string str3;
    std::string str4;
    std::string json_payload;
    float num1 = 0.0f;
    float num2 = 0.0f;
    float num3 = 0.0f;
    uint64 uint1 = 0;
    uint32 uint2 = 0;
    int32 int1 = 0;
    bool flag1 = false;
    bool flag2 = false;
};

struct QuestSummary
{
    uint32 quest_id = 0;
    std::string title;
    bool completed = false;
    std::string progress;
};

struct ItemSummary
{
    uint32 entry = 0;
    std::string name;
    uint32 count = 1;
    uint32 item_class = 0;
};

struct UnitSummary
{
    uint64 guid = 0;
    std::string name;
    uint32 entry = 0;
    uint32 level = 0;
    int32 hp_pct = 100;
    float distance_yd = 0.0f;
    bool is_player = false;
    bool is_hostile = false;
    bool is_friendly = false;
    uint32 npc_flags = 0;
};

struct ObjectSummary
{
    uint64 guid = 0;
    std::string name;
    uint32 entry = 0;
    float distance_yd = 0.0f;
};

struct BuffSummary
{
    uint32 spell_id = 0;
    std::string spell_name;
    uint64 caster_guid = 0;
    bool is_positive = true;
    int32 duration_ms = 0;
    uint8 dispel_type = 0;
    uint8 stacks = 1;
};

struct CombatMetricsData
{
    uint32 melee_attackers = 0;
    uint32 nearby_hostiles_count = 0;
    uint32 damage_immune_attackers = 0;
    int32 max_victim_hp_pct = 100;
    float hp_loss_pct_per_sec = 0.0f;
    float time_to_die_s = 999.0f;
    std::string active_directive;
    uint32 directive_elapsed_ms = 0;
    bool survival_item_used = false;
};

struct TickQuery
{
    std::string hook_name;
    uint64 bot_guid = 0;
    std::string bot_name;
    std::string bot_class;
    std::string gender;
    uint32 spec = 0;
    uint32 level = 1;
    std::string zone;
    std::string area;
    int32 hp_pct = 100;
    int32 mana_pct = 100;
    bool in_combat = false;
    bool is_moving = false;
    bool is_mounted = false;
    bool is_casting = false;
    uint32 current_cast_spell_id = 0;
    bool is_swimming = false;
    bool is_underwater = false;
    bool is_rooted = false;
    uint8 stand_state = 0;
    bool in_instance = false;
    bool in_group = false;
    std::string party_mode = "controlled";
    bool manual_travel = false;
    uint32 attackers_count = 0;
    bool in_pvp = false;
    std::string last_rule;
    bool agenda_available = false;
    uint32 map_id = 0;
    float pos_x = 0.0f;
    float pos_y = 0.0f;
    float pos_z = 0.0f;
    CombatMetricsData metrics;
    std::vector<QuestSummary> quests;
    std::vector<ItemSummary> inventory;
    std::vector<UnitSummary> nearby_units;
    std::vector<ObjectSummary> nearby_objects;
    std::vector<BuffSummary> buffs;
};

struct TickVerdict
{
    DecisionKind kind = DecisionKind::Default;
    std::string directive;
    std::string reason;
    bool suppress_native = false;
    float distance_yd = 45.0f;
    float min_clearance_yd = 18.0f;
    bool prefer_hub = true;
    bool use_escape_tools = true;
    uint32 commit_ms = 12000u;
    uint32 cooldown_ms = 20000u;
    std::vector<ActionEffectData> effects;
};

struct WorldEventNotice
{
    std::string event_name;
    uint64 bot_guid = 0;
    std::string bot_name;
    std::string bot_class;
    std::string zone;
    std::string area;
    uint32 level = 1;
    int32 hp_pct = 100;
    int32 mana_pct = 100;
    bool is_bot = false;
    bool in_combat = false;
    bool in_group = false;
    bool in_instance = false;
    std::vector<std::pair<std::string, std::string>> data_str;
    std::vector<std::pair<std::string, int64>> data_int;
};

struct TradeOfferSnapshot
{
    uint64 bot_guid = 0;
    uint64 partner_guid = 0;
    uint64 copper_received = 0;
    uint64 copper_given = 0;
    uint32 max_quality_received = 0;
    bool has_upgrade = false;
    std::vector<std::string> items_received;
    std::vector<std::string> items_given;
};

struct DecisionVerdict
{
    DecisionKind kind = DecisionKind::Default;
    std::string intent_name;
    std::string spell_name;
    std::string reason;
    float numeric_param = 0.0f;
};

struct SocialObserveEvent
{
    uint64 bot_guid = 0;
    uint32 account_id = 0;
    bool is_pool_account = false;
    std::string bot_name;
    std::string bot_class;
    std::string gender;
    uint32 spec = 0;
    uint32 level = 1;
    std::string zone;
    std::string area;
    bool in_combat = false;
    bool is_afk = false;
    bool in_instance = false;
    bool in_group = false;
    std::string party_mode = "controlled";
    std::string hook_name = "social.should_reply";
    std::string channel;
    std::string sender_name;
    std::string text;
    float distance_yd = 0.0f;
    bool from_is_bot = false;
};

struct PartyRouteQuery
{
    std::string sender_name;
    std::string text;
    std::vector<std::string> party_bot_names;
    std::vector<std::string> mentioned_bots;
    bool in_instance = false;
};

struct PartyRouteVerdict
{
    DecisionKind kind = DecisionKind::Default;
    std::vector<std::string> target_bots;
    uint32 reply_budget = 1;
    std::string action_mode;
};

struct CombatRuleQuery
{
    uint64 bot_guid = 0;
    std::string bot_name;
    std::string bot_class;
    std::string gender;
    uint32 spec = 0;
    uint32 level = 1;
    int32 hp_pct = 100;
    int32 mana_pct = 100;
    bool in_combat = false;
    bool is_moving = false;
    bool in_instance = false;
    bool in_pvp = false;
    bool has_wand = false;
    std::string rule_name;
    uint64 victim_guid = 0;
    float victim_distance_yd = 0.0f;
};

using SocialObserveFn = void(*)(SocialObserveEvent const& ev);
using SocialDecisionFn = DecisionVerdict(*)(SocialObserveEvent const& ev);
using PartyRouteFn = PartyRouteVerdict(*)(PartyRouteQuery const& q);
using CombatRuleFn = DecisionVerdict(*)(CombatRuleQuery const& q);
using SessionLifecycleFn = void(*)(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened);
using BridgeEventRouteFn = bool(*)(uint64 event_id, std::string const& event_type, std::string const& category, std::string const& payload_json);
using BridgeReplyDrainFn = void(*)(std::vector<std::string>& out_lines);
using BridgeTransportAliveFn = bool(*)();

// ADR-014A generic bus hooks
using HasActiveHookFn = bool(*)(char const* hook_name);
using RequiredCapabilitiesFn = uint32(*)(char const* hook_name);
using TickDecisionFn = TickVerdict(*)(TickQuery const& q);
using WorldEventFn = void(*)(WorldEventNotice const& ev);
using TradeSnapshotFn = void(*)(TradeOfferSnapshot const& snap);
using QueueMomentBridgeFn = bool(*)(uint64 bot_guid, std::string const& what, std::string const& detail,
                                    std::string const& example, bool& out_moments_on);
using NoteRecentChatBridgeFn = void(*)(std::string const& scope_key, std::string const& who, std::string const& text);
using IsBotPlayerFn = bool(*)(uint64 bot_guid);

void RegisterSocialObserveHook(SocialObserveFn fn);
bool HasSocialObserveHook();
void NotifySocialObserve(SocialObserveEvent const& ev);

void RegisterSocialDecisionHook(SocialDecisionFn fn);
bool HasSocialDecisionHook();
DecisionVerdict QuerySocialDecision(SocialObserveEvent const& ev);

void RegisterPartyRouteHook(PartyRouteFn fn);
bool HasPartyRouteHook();
PartyRouteVerdict QueryPartyRoute(PartyRouteQuery const& q);

void RegisterCombatRuleHook(CombatRuleFn fn);
bool HasCombatRuleHook();
DecisionVerdict QueryCombatRule(CombatRuleQuery const& q);

void RegisterSessionLifecycleHook(SessionLifecycleFn fn);
bool HasSessionLifecycleHook();
void NotifySessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened);

void RegisterBridgeEventRouteHook(BridgeEventRouteFn fn);
bool RouteBridgeEvent(uint64 event_id, std::string const& event_type, std::string const& category, std::string const& payload_json);

void RegisterBridgeReplyDrainHook(BridgeReplyDrainFn fn);
void DrainBridgeReplies(std::vector<std::string>& out_lines);

void RegisterBridgeTransportAliveHook(BridgeTransportAliveFn fn);
bool IsBridgeTransportAlive();

void RegisterHasActiveHook(HasActiveHookFn fn);
bool HasActiveHook(char const* hook_name);

void RegisterRequiredCapabilitiesHook(RequiredCapabilitiesFn fn);
uint32 RequiredCapabilities(char const* hook_name);

void RegisterTickDecisionHook(TickDecisionFn fn);
bool HasTickDecisionHook();
TickVerdict QueryTickDecision(TickQuery const& q);

void RegisterWorldEventHook(WorldEventFn fn);
bool HasWorldEventHook();
void NotifyWorldEvent(WorldEventNotice const& ev);

void RegisterTradeSnapshotHook(TradeSnapshotFn fn);
void NotifyTradeSnapshot(TradeOfferSnapshot const& snap);

void RegisterQueueMomentBridgeHook(QueueMomentBridgeFn fn);
bool QueueMomentBridge(uint64 bot_guid, std::string const& what, std::string const& detail,
                       std::string const& example, bool& out_moments_on);

void RegisterNoteRecentChatBridgeHook(NoteRecentChatBridgeFn fn);
void NoteRecentChatBridge(std::string const& scope_key, std::string const& who, std::string const& text);

void RegisterIsBotPlayerHook(IsBotPlayerFn fn);
bool IsBotPlayer(uint64 bot_guid);
// Apply a typed plan control using the same authorization and parser as the addon.
bool ApplyPlanControl(uint64 bot_guid, std::string const& caller, std::string const& op,
                      std::string const& value, float distance, bool enabled, bool& traveling);

} // namespace Playerbot::AnimaHooks
