#include "PlayerbotAnimaHooks.h"

#include <atomic>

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

} // namespace Playerbot::AnimaHooks
