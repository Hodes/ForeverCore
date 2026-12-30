#include "PlayerbotAnimaHooks.h"

#include <atomic>
#include <cmath>
#include "Bot/BotAI.h"
#include "Bot/BotCommandParser.h"
#include "Bot/BotBridgeHodesExt.h"
#include "Bot/BotRegistry.h"
#include "Services.h"
#include "Fleet/OwnerRegistry.h"
#include "Fleet/BotPopulationManager.h"
#include <algorithm>
#include "ObjectAccessor.h"
#include "Player.h"
#include "Map.h"
#include "MotionMaster.h"
#include "GameTime.h"

namespace Playerbot::AnimaHooks {

namespace {
std::atomic<SocialObserveFn> g_socialObserveHook{ nullptr };
std::atomic<SocialDecisionFn> g_socialDecisionHook{ nullptr };
std::atomic<PartyRouteFn> g_partyRouteHook{ nullptr };
std::atomic<CombatRuleFn> g_combatRuleHook{ nullptr };
std::atomic<SessionLifecycleFn> g_sessionLifecycleHook{ nullptr };
std::atomic<BridgeEventRouteFn> g_bridgeEventRouteHook{ nullptr };
std::atomic<BridgeReplyDrainFn> g_bridgeReplyDrainHook{ nullptr };
std::atomic<BridgeTransportAliveFn> g_bridgeTransportAliveHook{ nullptr };
std::atomic<HasActiveHookFn> g_hasActiveHook{ nullptr };
std::atomic<RequiredCapabilitiesFn> g_requiredCapsHook{ nullptr };
std::atomic<TickDecisionFn> g_tickDecisionHook{ nullptr };
std::atomic<WorldEventFn> g_worldEventHook{ nullptr };
std::atomic<TradeSnapshotFn> g_tradeSnapshotHook{ nullptr };
std::atomic<QueueMomentBridgeFn> g_queueMomentBridgeHook{ nullptr };
std::atomic<NoteRecentChatBridgeFn> g_noteRecentChatBridgeHook{ nullptr };
std::atomic<IsBotPlayerFn> g_isBotPlayerHook{ nullptr };
}

void RegisterSocialObserveHook(SocialObserveFn fn)
{
    g_socialObserveHook.store(fn, std::memory_order_release);
}

bool HasSocialObserveHook()
{
    return g_socialObserveHook.load(std::memory_order_acquire) != nullptr;
}

void NotifySocialObserve(SocialObserveEvent const& ev)
{
    if (SocialObserveFn fn = g_socialObserveHook.load(std::memory_order_acquire))
        fn(ev);
}

void RegisterSocialDecisionHook(SocialDecisionFn fn)
{
    g_socialDecisionHook.store(fn, std::memory_order_release);
}

bool HasSocialDecisionHook()
{
    return g_socialDecisionHook.load(std::memory_order_acquire) != nullptr;
}

DecisionVerdict QuerySocialDecision(SocialObserveEvent const& ev)
{
    if (SocialDecisionFn fn = g_socialDecisionHook.load(std::memory_order_acquire))
        return fn(ev);
    return {};
}

void RegisterPartyRouteHook(PartyRouteFn fn)
{
    g_partyRouteHook.store(fn, std::memory_order_release);
}

bool HasPartyRouteHook()
{
    return g_partyRouteHook.load(std::memory_order_acquire) != nullptr;
}

PartyRouteVerdict QueryPartyRoute(PartyRouteQuery const& q)
{
    if (PartyRouteFn fn = g_partyRouteHook.load(std::memory_order_acquire))
        return fn(q);
    return {};
}

void RegisterCombatRuleHook(CombatRuleFn fn)
{
    g_combatRuleHook.store(fn, std::memory_order_release);
}

bool HasCombatRuleHook()
{
    return g_combatRuleHook.load(std::memory_order_acquire) != nullptr;
}

DecisionVerdict QueryCombatRule(CombatRuleQuery const& q)
{
    if (CombatRuleFn fn = g_combatRuleHook.load(std::memory_order_acquire))
        return fn(q);
    return {};
}

void RegisterSessionLifecycleHook(SessionLifecycleFn fn)
{
    g_sessionLifecycleHook.store(fn, std::memory_order_release);
}

bool HasSessionLifecycleHook()
{
    return g_sessionLifecycleHook.load(std::memory_order_acquire) != nullptr;
}

void NotifySessionLifecycle(uint64 bot_guid, uint32 account_id, bool is_pool_account, char const* bot_name, bool opened)
{
    if (SessionLifecycleFn fn = g_sessionLifecycleHook.load(std::memory_order_acquire))
        fn(bot_guid, account_id, is_pool_account, bot_name, opened);
}

void RegisterBridgeEventRouteHook(BridgeEventRouteFn fn)
{
    g_bridgeEventRouteHook.store(fn, std::memory_order_release);
}

bool RouteBridgeEvent(uint64 event_id, std::string const& event_type, std::string const& category, std::string const& payload_json)
{
    if (BridgeEventRouteFn fn = g_bridgeEventRouteHook.load(std::memory_order_acquire))
        return fn(event_id, event_type, category, payload_json);
    return false;
}

void RegisterBridgeReplyDrainHook(BridgeReplyDrainFn fn)
{
    g_bridgeReplyDrainHook.store(fn, std::memory_order_release);
}

void DrainBridgeReplies(std::vector<std::string>& out_lines)
{
    if (BridgeReplyDrainFn fn = g_bridgeReplyDrainHook.load(std::memory_order_acquire))
        fn(out_lines);
}

void RegisterBridgeTransportAliveHook(BridgeTransportAliveFn fn)
{
    g_bridgeTransportAliveHook.store(fn, std::memory_order_release);
}

bool IsBridgeTransportAlive()
{
    if (BridgeTransportAliveFn fn = g_bridgeTransportAliveHook.load(std::memory_order_acquire))
        return fn();
    return false;
}

void RegisterHasActiveHook(HasActiveHookFn fn)
{
    g_hasActiveHook.store(fn, std::memory_order_release);
}

bool HasActiveHook(char const* hook_name)
{
    if (!hook_name || !*hook_name)
        return false;
    if (HasActiveHookFn fn = g_hasActiveHook.load(std::memory_order_acquire))
        return fn(hook_name);
    return false;
}

void RegisterRequiredCapabilitiesHook(RequiredCapabilitiesFn fn)
{
    g_requiredCapsHook.store(fn, std::memory_order_release);
}

uint32 RequiredCapabilities(char const* hook_name)
{
    if (!hook_name || !*hook_name)
        return Cap_None;
    if (RequiredCapabilitiesFn fn = g_requiredCapsHook.load(std::memory_order_acquire))
        return fn(hook_name);
    return Cap_None;
}

void RegisterTickDecisionHook(TickDecisionFn fn)
{
    g_tickDecisionHook.store(fn, std::memory_order_release);
}

bool HasTickDecisionHook()
{
    return g_tickDecisionHook.load(std::memory_order_acquire) != nullptr;
}

TickVerdict QueryTickDecision(TickQuery const& q)
{
    if (TickDecisionFn fn = g_tickDecisionHook.load(std::memory_order_acquire))
        return fn(q);
    return {};
}

void RegisterWorldEventHook(WorldEventFn fn)
{
    g_worldEventHook.store(fn, std::memory_order_release);
}

bool HasWorldEventHook()
{
    return g_worldEventHook.load(std::memory_order_acquire) != nullptr;
}

void NotifyWorldEvent(WorldEventNotice const& ev)
{
    if (WorldEventFn fn = g_worldEventHook.load(std::memory_order_acquire))
        fn(ev);
}

void RegisterTradeSnapshotHook(TradeSnapshotFn fn)
{
    g_tradeSnapshotHook.store(fn, std::memory_order_release);
}

void NotifyTradeSnapshot(TradeOfferSnapshot const& snap)
{
    if (TradeSnapshotFn fn = g_tradeSnapshotHook.load(std::memory_order_acquire))
        fn(snap);
}

void RegisterQueueMomentBridgeHook(QueueMomentBridgeFn fn)
{
    g_queueMomentBridgeHook.store(fn, std::memory_order_release);
}

bool QueueMomentBridge(uint64 bot_guid, std::string const& what, std::string const& detail,
                       std::string const& example, bool& out_moments_on)
{
    out_moments_on = false;
    if (QueueMomentBridgeFn fn = g_queueMomentBridgeHook.load(std::memory_order_acquire))
        return fn(bot_guid, what, detail, example, out_moments_on);
    return false;
}

void RegisterNoteRecentChatBridgeHook(NoteRecentChatBridgeFn fn)
{
    g_noteRecentChatBridgeHook.store(fn, std::memory_order_release);
}

void NoteRecentChatBridge(std::string const& scope_key, std::string const& who, std::string const& text)
{
    if (NoteRecentChatBridgeFn fn = g_noteRecentChatBridgeHook.load(std::memory_order_acquire))
        fn(scope_key, who, text);
}

void RegisterIsBotPlayerHook(IsBotPlayerFn fn)
{
    g_isBotPlayerHook.store(fn, std::memory_order_release);
}

bool IsBotPlayer(uint64 bot_guid)
{
    if (IsBotPlayerFn fn = g_isBotPlayerHook.load(std::memory_order_acquire))
        return fn(bot_guid);
    return false;
}

bool ApplyPlanControl(uint64 bot_guid, std::string const& caller, std::string const& op,
                      std::string const& value, float distance, bool enabled, bool& traveling)
{
    traveling = false;
    Player* bot = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(bot_guid));
    Player* sender = ObjectAccessor::FindPlayerByName(caller);
    if (!bot || !sender || !BotCommandParser::ControlsForGroupOrder(sender, bot))
        return false;
    BotAI* ai = Services::Registry().ai(bot_guid);
    if (!ai)
        return false;
    auto order = [&](std::string const& command)
    {
        return BotCommandParser::DispatchSingle(sender, bot, command, "anima-plan");
    };
    if (op == "set_party_mode" || op == "free_mode" || op == "resume")
    {
        std::string detail;
        bool clear = false;
        if (op != "set_party_mode" || value == "free")
            return BridgeHodesExt::RunPartyFree(bot, ai, detail, clear).empty();
        if (value == "orbit")
            return BridgeHodesExt::RunPartyOrbit(bot, ai, detail, clear).empty();
        if (value != "controlled")
            return false;
        ai->set_party_mode(BotAI::PartyMode::Controlled, true);
        return true;
    }
    if (op == "follow" || op == "travel_to_player")
    {
        if (!value.empty() && value != caller)
        {
            if (op == "follow")
            {
                Player* follow_target = ObjectAccessor::FindPlayerByName(value);
                if (follow_target && follow_target != bot &&
                    bot->GetGroup() && follow_target->GetGroup() == bot->GetGroup() &&
                    follow_target->GetMap() == bot->GetMap() && bot->IsAlive())
                {
                    float const dist = ai->follow_distance() > 0.f ? ai->follow_distance() : 4.0f;
                    ai->clear_manual_travel();
                    ai->set_party_mode(BotAI::PartyMode::Controlled, true);
                    ai->enter_manual(BotAI::OwnerCommand::Follow, follow_target->GetGUID(), GameTime::GetGameTimeMS());
                    bot->GetMotionMaster()->MoveFollow(follow_target, dist, float(M_PI));
                    return true;
                }
            }
            return false;
        }
        if (bot->GetMap() && sender->GetMap() && !bot->GetMap()->Instanceable() && !sender->GetMap()->Instanceable() &&
            (sender->GetMap() != bot->GetMap() || bot->GetDistance(sender) > 80.0f))
        {
            BridgeHodesExt::StartManualTravel(bot, sender, ai, sender->GetMapId(), sender->GetPositionX(),
                sender->GetPositionY(), sender->GetPositionZ(), true);
            traveling = true;
            return true;
        }
        if (sender->GetMap() != bot->GetMap())
            return false;
        if (op == "travel_to_player")
        {
            if (!bot->IsAlive() || bot->IsInCombat())
                return false;
            std::string detail;
            bool clear = false;
            if (!BridgeHodesExt::RunPartyFree(bot, ai, detail, clear).empty())
                return false;
            ai->clear_manual_travel();
            bot->GetMotionMaster()->MovePoint(0, sender->GetPositionX(), sender->GetPositionY(), sender->GetPositionZ());
            return true;
        }
        if (!order("follow"))
            return false;
        ai->set_party_mode(BotAI::PartyMode::Controlled, true);
        ai->clear_manual_travel();
        return true;
    }
    if (op == "summon")
    {
        if (sender->IsInCombat() || !Services::Population().BringToOwner(sender, bot, "summon order").empty())
            return false;
        ai->clear_manual_travel();
        ai->set_party_mode(BotAI::PartyMode::Controlled, true);
        ai->enter_manual(BotAI::OwnerCommand::Follow, sender->GetGUID(), GameTime::GetGameTimeMS());
        ai->set_last_owner_name(sender->GetName());
        return true;
    }
    if (op == "stay" || op == "hold")
    {
        ai->clear_manual_travel();
        return order(op) && ai->owner_command() == (op == "stay" ? BotAI::OwnerCommand::Stay : BotAI::OwnerCommand::Hold);
    }
    if (op == "set_stance" && (value == "passive" || value == "defensive" || value == "aggressive"))
    {
        auto const expected = value == "passive" ? BotAI::OwnerStance::NoFight :
            value == "aggressive" ? BotAI::OwnerStance::Aggressive : BotAI::OwnerStance::Passive;
        return order(value) && ai->owner_stance() == expected;
    }
    if (op == "set_follow_distance" && std::isfinite(distance) && distance >= 2.0f && distance <= 20.0f)
        return order("distance " + std::to_string(int(std::lround(distance)))) && ai->follow_distance() == distance;
    if (op == "set_formation" && (value == "circle" || value == "arrow" || value == "line" || value == "none"))
        return order("formation " + value) && ai->formation_type() == ParseFormationType(value.c_str());
    if (op == "set_spacing" && (value == "tight" || value == "close" || value == "spread"))
    {
        FormationSpacing expected;
        return ParseFormationSpacing(value.c_str(), expected) && order("spacing " + value) && ai->formation_spacing() == expected;
    }
    if (op == "set_aoe" || op == "set_gather")
        return order(std::string(op == "set_aoe" ? "aoe " : "gather ") + (enabled ? "on" : "off")) &&
            (op == "set_aoe" ? !ai->aoe_denied() : ai->gather_ordered()) == enabled;
    if (op == "set_role" && (value == "tank" || value == "healer" || value == "dps" || value == "clear"))
    {
        Role const expected = value == "tank" ? Role::Tank : value == "healer" ? Role::Healer :
            value == "dps" ? Role::Dps : Role::Unknown;
        return order("setrole " + value) && ai->role_override() == expected;
    }
    if (op == "set_loot" && (value == "all" || value == "normal"))
        return order(value == "all" ? "loot all" : "loot") && ai->loot_all() == (value == "all");
    if (op == "set_combat_strategy" && (value == "max dps" || value == "save mana" || value == "normal"))
        return order(value) && ai->tactic_burn() == (value == "max dps") && ai->tactic_save_mana() == (value == "save mana");
    if (op == "set_crowd_control")
        return BotCommandParser::ApplyCcOrder(sender, enabled ? "crowdcontrol on" : "crowdcontrol off", "anima-plan");
    if (op == "set_dungeon_lead" && (value == "on" || value == "pause" || value == "off"))
        return BotCommandParser::ApplyLeadOrder(sender, "lead " + value, "anima-plan");
    bool const words = !value.empty() && value.size() <= 60 && std::all_of(value.begin(), value.end(), [](unsigned char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == ' ';
    });
    if (op == "set_focus_heal" && words)
        return order("focus heal " + value);
    if (op == "set_spec" || op == "set_gear_mode")
    {
        if (!Services::Owners().GetOwner(bot_guid).account_id)
            return false;
        if (op == "set_spec" && words)
            return order("setspec " + value);
        if (op == "set_gear_mode" && (value == "match" || value == "best" || value == "t1" || value == "t2" || value == "t3"))
            return order("gear " + value);
        return false;
    }
    bool const marker = value == "star" || value == "circle" || value == "diamond" || value == "triangle" ||
        value == "moon" || value == "square" || value == "cross" || value == "skull" || value == "clear";
    if (op == "assign_marker" && marker)
        return order(value == "clear" ? "assign clear " + bot->GetName() : "assign " + bot->GetName() + " " + value);
    if (op == "set_tank_marker" && marker)
        return order("tank " + bot->GetName() + " " + value);
    if (op == "place_formation" && (value == "close" || value == "circle" || value == "arc" || value == "spread" ||
        value == "line" || value == "column" || value == "spear" || value == "arrow"))
        return BotCommandParser::ApplyPlaceOrder(sender, "place " + value + " normal here " + bot->GetName(), "anima-plan");
    if (op == "native_order")
    {
        if (value == "ignore clear")
            return BotCommandParser::ApplyIgnoreOrder(sender, value, "anima-plan");
        if (value == "place follow")
            return BotCommandParser::ApplyPlaceOrder(sender, value + " " + bot->GetName(), "anima-plan");
        static constexpr std::string_view commands[] = { "attack", "pull", "pull back", "fallback", "rally here", "release",
            "flee", "repair", "sell grey", "equip upgrades", "mount", "dismount", "sit", "stand", "reset", "leave",
            "set main tank", "clear tanks" };
        if (std::find(std::begin(commands), std::end(commands), value) != std::end(commands))
            return order(value);
    }
    return false;
}

} // namespace Playerbot::AnimaHooks
