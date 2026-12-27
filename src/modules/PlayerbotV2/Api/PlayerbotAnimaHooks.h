// PlayerbotAnimaHooks.h
//
// Decoupled C++ hook surface for the optional HodesAnima module (ADR-013 A2/A3).
// Contains NO Python or gRPC headers so PlayerbotV2 stays completely independent
// of any scripting/transport dependency. When HodesAnima is disabled or not
// compiled, hooks remain null and every call site is a single atomic load.

#pragma once

#include "Define.h"
#include <cstdint>
#include <string>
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

} // namespace Playerbot::AnimaHooks
