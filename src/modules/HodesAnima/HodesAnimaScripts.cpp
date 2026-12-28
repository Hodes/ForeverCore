#include "Movement/HodesAnimaMovement.h"
#include "Runtime/AnimaPythonRuntime.h"
#include "State/SoulCache.h"
#include "Transport/GrpcClient.h"

#include "Bag.h"
#include "Chat.h"
#include "ChatCommand.h"
#include "Creature.h"
#include "DB2Structure.h"
#include "GameObject.h"
#include "Group.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "Loot.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestPackets.h"
#include "RBAC.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SocialMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "TradeData.h"
#include "WorldSession.h"

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
#include "PlayerbotAnimaHooks.h"
#include "PlayerbotMovement.h"
#endif

using namespace Trinity::ChatCommands;

namespace {

#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
std::mutex g_moment_cd_mtx;
std::unordered_map<std::string, std::chrono::steady_clock::time_point> g_moment_cooldowns;

void OnSessionLifecycleDispatch(uint64 bot_guid, uint32 account_id, bool is_pool_account,
                                char const* bot_name, bool opened)
{
    HodesAnima::Runtime::OnSessionLifecycle(bot_guid, account_id, is_pool_account, bot_name, opened);
    HodesAnima::Transport::NotifySessionLifecycle(bot_guid, account_id, is_pool_account, bot_name, opened);
}

std::string ClassSlug(uint8 cls)
{
    switch (cls)
    {
        case CLASS_WARRIOR: return "warrior";
        case CLASS_PALADIN: return "paladin";
        case CLASS_HUNTER:  return "hunter";
        case CLASS_ROGUE:   return "rogue";
        case CLASS_PRIEST:  return "priest";
        case CLASS_SHAMAN:  return "shaman";
        case CLASS_MAGE:    return "mage";
        case CLASS_WARLOCK: return "warlock";
        case CLASS_DRUID:   return "druid";
        default:            return "unknown";
    }
}

Playerbot::AnimaHooks::WorldEventNotice MakePlayerNotice(char const* event_name, Player* player)
{
    Playerbot::AnimaHooks::WorldEventNotice ev;
    ev.event_name = event_name;
    ev.bot_guid = player->GetGUID().GetCounter();
    ev.bot_name = player->GetName();
    ev.bot_class = ClassSlug(player->GetClass());
    ev.level = player->GetLevel();
    ev.hp_pct = player->GetMaxHealth() > 0 ? int32((int64(player->GetHealth()) * 100) / player->GetMaxHealth()) : 100;
    uint32 const max_mana = player->GetMaxPower(POWER_MANA);
    ev.mana_pct = max_mana > 0 ? int32((int64(player->GetPower(POWER_MANA)) * 100) / max_mana) : 100;
    ev.zone = std::to_string(player->GetZoneId());
    ev.area = std::to_string(player->GetAreaId());
    ev.in_combat = player->IsInCombat();
    ev.in_group = player->GetGroup() != nullptr;
    ev.in_instance = player->GetMap() && player->GetMap()->Instanceable();
    ev.is_bot = Playerbot::AnimaHooks::IsBotPlayer(ev.bot_guid);
    return ev;
}

Emote ResolveEmote(std::string const& name)
{
    if (name == "wave")   return EMOTE_ONESHOT_WAVE;
    if (name == "cheer")  return EMOTE_ONESHOT_CHEER;
    if (name == "laugh")  return EMOTE_ONESHOT_LAUGH;
    if (name == "bow")    return EMOTE_ONESHOT_BOW;
    if (name == "salute") return EMOTE_ONESHOT_SALUTE;
    if (name == "cry")    return EMOTE_ONESHOT_CRY;
    if (name == "roar")   return EMOTE_ONESHOT_ROAR;
    if (name == "dance")  return EMOTE_ONESHOT_DANCE;
    if (name == "yes" || name == "nod") return EMOTE_ONESHOT_YES;
    if (name == "no")     return EMOTE_ONESHOT_NO;
    if (name == "shrug" || name == "question") return EMOTE_ONESHOT_QUESTION;
    if (name == "point")  return EMOTE_ONESHOT_POINT;
    if (name == "thank" || name == "thanks") return EMOTE_ONESHOT_BOW;
    return EMOTE_ONESHOT_NONE;
}

uint32 PickRoleSpell(Player* player, std::string const& role)
{
    if (!player)
        return 0;
    auto first_known = [&](std::initializer_list<uint32> ids) -> uint32 {
        for (uint32 id : ids)
            if (player->HasSpell(id))
                return id;
        return 0;
    };
    if (role == "resurrect")
        return first_known({ 2006, 2008, 7328, 20484, 50769 });
    if (role == "buff")
        return first_known({ 1243, 1459, 1126, 19740, 20217 });
    if (role == "heal")
        return first_known({ 2050, 2061, 635, 331, 5185 });
    if (role == "cleanse")
        return first_known({ 527, 4987, 526, 2782, 2893, 475 });
    return 0;
}

uint32 FindKnownMountSpell(Player* player)
{
    if (!player)
        return 0;
    for (auto const& [spell_id, ps] : player->GetSpellMap())
    {
        if (ps.state == PLAYERSPELL_REMOVED || !ps.active || ps.disabled)
            continue;
        SpellInfo const* info = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE);
        if (info && info->HasAura(SPELL_AURA_MOUNTED))
            return spell_id;
    }
    return 0;
}

Item* FindBagItem(Player* player, uint32 entry_id, std::string const& item_name, bool allow_quest, bool allow_hearthstone)
{
    if (!player)
        return nullptr;
    auto check = [&](Item* it) -> bool {
        if (!it)
            return false;
        ItemTemplate const* tmpl = it->GetTemplate();
        if (!tmpl)
            return false;
        if (tmpl->GetClass() == ITEM_CLASS_WEAPON || tmpl->GetClass() == ITEM_CLASS_ARMOR)
            return false;
        if (!allow_quest && tmpl->GetClass() == ITEM_CLASS_QUEST)
            return false;
        if (!allow_hearthstone && it->GetEntry() == 6948)
            return false;
        if (entry_id > 0 && it->GetEntry() == entry_id)
            return true;
        if (!item_name.empty())
        {
            std::string const nm = tmpl->GetName(DEFAULT_LOCALE);
            if (nm == item_name || nm.find(item_name) != std::string::npos)
                return true;
        }
        return false;
    };

    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot); check(it))
            return it;
    for (uint8 bag_slot = INVENTORY_SLOT_BAG_START; bag_slot < INVENTORY_SLOT_BAG_END; ++bag_slot)
    {
        if (Bag* bag = player->GetBagByPos(bag_slot))
        {
            for (uint32 slot = 0; slot < bag->GetBagSize(); ++slot)
                if (Item* it = bag->GetItemByPos(slot); check(it))
                    return it;
        }
    }
    return nullptr;
}

void ExecutePendingEffect(HodesAnima::Runtime::PendingWorldEffect const& item)
{
    auto const& eff = item.effect;
    if (eff.kind == "queue_moment")
    {
        std::string const cd_key = std::to_string(item.bot_guid) + ":" + eff.str1;
        auto const now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lk(g_moment_cd_mtx);
            if (g_moment_cooldowns.size() > 2048)
                g_moment_cooldowns.clear();
            auto it = g_moment_cooldowns.find(cd_key);
            if (it != g_moment_cooldowns.end() && now < it->second)
                return;
            g_moment_cooldowns[cd_key] = now + std::chrono::milliseconds(eff.uint2 > 0 ? eff.uint2 : 30000u);
        }

        bool moments_on = false;
        bool const queued = Playerbot::AnimaHooks::QueueMomentBridge(
            item.bot_guid, eff.str1, eff.str2, eff.str3, moments_on);
        if (!queued && !moments_on && eff.flag1 && !eff.str3.empty())
        {
            if (Player* p = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(item.bot_guid)))
            {
                if (p->GetGroup())
                    p->Say(eff.str3, LANG_UNIVERSAL);
                else
                    p->Say(eff.str3, LANG_UNIVERSAL);
            }
        }
        return;
    }

    Player* p = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(item.bot_guid));
    if (!p || !p->IsInWorld())
        return;

    if (eff.kind == "emote")
    {
        if (Emote em = ResolveEmote(eff.str1); em != EMOTE_ONESHOT_NONE)
            p->HandleEmoteCommand(em);
        return;
    }

    if (eff.kind == "chat")
    {
        if (eff.str2.empty())
            return;
        if (eff.str1 == "yell")
            p->Yell(eff.str2, LANG_UNIVERSAL);
        else if (eff.str1 == "emote")
            p->TextEmote(eff.str2);
        else if (eff.str1 == "whisper" && !eff.str3.empty())
        {
            if (Player* target = ObjectAccessor::FindPlayerByName(eff.str3))
                p->Whisper(eff.str2, LANG_UNIVERSAL, target);
        }
        else
            p->Say(eff.str2, LANG_UNIVERSAL);
        return;
    }

    if (eff.kind == "cast_spell")
    {
        if (!p->IsAlive() || p->IsNonMeleeSpellCast(false))
            return;
        uint32 spell_id = eff.uint2 > 0 ? eff.uint2 : PickRoleSpell(p, eff.str1);
        if (spell_id == 0 || !p->HasSpell(spell_id))
            return;
        Unit* target = p;
        if (eff.uint1 > 0)
        {
            if (Player* tp = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(eff.uint1)))
                target = tp;
            else
                return;
        }
        else if (!eff.str2.empty() && eff.str2 != "self")
        {
            if (Player* tp = ObjectAccessor::FindPlayerByName(eff.str2))
                target = tp;
            else
                return;
        }
        if (target->GetMap() != p->GetMap())
            return;
        if (eff.str1 == "resurrect")
        {
            if (target->IsAlive())
                return;
        }
        else if (target != p && !target->IsAlive())
            return;
        p->CastSpell(target, spell_id, false);
        return;
    }

    if (eff.kind == "move_to")
    {
        if (p->IsAlive())
            p->GetMotionMaster()->MovePoint(0, eff.num1, eff.num2, eff.num3);
        return;
    }

    if (eff.kind == "hold_position" || eff.kind == "stop_attack")
    {
        if (eff.kind == "stop_attack")
            p->AttackStop();
        else
            p->StopMoving();
        return;
    }

    if (eff.kind == "plan_command")
    {
        std::string const& op = eff.str1;
        if (op == "move_to_player" || op == "follow")
        {
            Player* target = !eff.str2.empty() ? ObjectAccessor::FindPlayerByName(eff.str2) : nullptr;
            if (!target && eff.uint1 > 0)
                target = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(eff.uint1));
            if (target && target->GetMap() == p->GetMap() && p->IsAlive())
            {
                if (op == "follow")
                    p->GetMotionMaster()->MoveFollow(target, 3.0f, float(M_PI));
                else
                    p->GetMotionMaster()->MovePoint(0, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ());
            }
            return;
        }
        if (op == "move_to_unit" && p->IsAlive())
        {
            Unit* u = nullptr;
            if (eff.int1 > 0)
                u = p->FindNearestCreature(uint32(eff.int1), 80.0f);
            if (!u && eff.uint1 > 0)
                u = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(eff.uint1));
            if (u)
                p->GetMotionMaster()->MovePoint(0, u->GetPositionX(), u->GetPositionY(), u->GetPositionZ());
            return;
        }
        if (op == "stay")
        {
            p->StopMoving();
            return;
        }
        if (op == "dismount")
        {
            if (p->IsMounted())
                p->Dismount();
            return;
        }
        if (op == "mount")
        {
            if (!p->IsMounted() && !p->IsInCombat())
            {
                uint32 const mount_spell = FindKnownMountSpell(p);
                if (mount_spell > 0)
                    p->CastSpell(p, mount_spell, false);
            }
            return;
        }
        if (op == "free_mode")
        {
            p->GetMotionMaster()->MoveIdle();
            return;
        }
        if (op == "move_to_object" && eff.int1 > 0 && p->IsAlive())
        {
            if (GameObject* go = p->FindNearestGameObject(uint32(eff.int1), 60.0f))
                p->GetMotionMaster()->MovePoint(0, go->GetPositionX(), go->GetPositionY(), go->GetPositionZ());
            return;
        }
        if (op == "interact_npc" && eff.int1 > 0 && p->IsAlive())
        {
            if (Creature* c = p->FindNearestCreature(uint32(eff.int1), 15.0f))
                p->SetFacingToObject(c);
            return;
        }
        if (op == "interact_object" && eff.int1 > 0 && p->IsAlive())
        {
            if (GameObject* go = p->FindNearestGameObject(uint32(eff.int1), 15.0f))
                go->Use(p);
            return;
        }
        if (op == "turn_in_quest" && eff.uint2 > 0 && p->IsAlive())
        {
            if (Quest const* q = sObjectMgr->GetQuestTemplate(eff.uint2))
            {
                if (Creature* c = (eff.int1 > 0 ? p->FindNearestCreature(uint32(eff.int1), 15.0f) : nullptr))
                {
                    if (p->CanRewardQuest(q, false))
                        p->RewardQuest(q, LootItemType::Item, 0, c, true);
                }
            }
            return;
        }
        if (op == "accept_quest" && eff.uint2 > 0 && p->IsAlive())
        {
            if (Quest const* q = sObjectMgr->GetQuestTemplate(eff.uint2))
            {
                if (Creature* c = (eff.int1 > 0 ? p->FindNearestCreature(uint32(eff.int1), 15.0f) : nullptr))
                {
                    if (p->CanTakeQuest(q, false))
                        p->AddQuestAndCheckCompletion(q, c);
                }
            }
            return;
        }
        if (op == "use_item" && p->IsAlive())
        {
            Item* it = FindBagItem(p, uint32(eff.int1 > 0 ? eff.int1 : 0), eff.str3, /*allow_quest=*/true, /*allow_hearthstone=*/true);
            if (!it)
                return;
            ItemTemplate const* tmpl = it->GetTemplate();
            if (!tmpl)
                return;
            if (tmpl->GetClass() != ITEM_CLASS_CONSUMABLE && tmpl->GetClass() != ITEM_CLASS_QUEST && it->GetEntry() != 6948)
                return;
            for (auto const& eff_info : tmpl->Effects)
            {
                if (eff_info->SpellID > 0 && eff_info->TriggerType == ITEM_SPELLTRIGGER_ON_USE)
                {
                    SpellCastTargets targets;
                    targets.SetUnitTarget(p);
                    p->CastItemUseSpell(it, uint32(eff_info->SpellID), targets, ObjectGuid::Empty, { 0, 0, 0 });
                    break;
                }
            }
            return;
        }
        if (op == "trade" && p->IsAlive() && !p->IsInCombat() && !eff.str2.empty())
        {
            Player* target = ObjectAccessor::FindPlayerByName(eff.str2);
            if (!target || target->GetMap() != p->GetMap() || !p->IsWithinDistInMap(target, 11.0f))
                return;
            if (p->GetTradeData() || target->GetTradeData())
                return;
            uint64 const copper = eff.num1 > 0.0f ? uint64(std::clamp(eff.num1, 0.0f, 100000.0f)) : 0u;
            Item* it = nullptr;
            if (eff.int1 > 0 || !eff.str3.empty())
            {
                it = FindBagItem(p, uint32(eff.int1 > 0 ? eff.int1 : 0), eff.str3, /*allow_quest=*/false, /*allow_hearthstone=*/false);
                if (!it || it->IsSoulBound())
                    return;
            }
            if (!it && copper == 0)
                return;
            p->InitiateTrade(target);
            if (TradeData* td = p->GetTradeData())
            {
                if (it)
                    td->SetItem(TradeSlots(0), it, true);
                if (copper > 0)
                    td->SetMoney(std::min<uint64>(copper, p->GetMoney()));
            }
            return;
        }
        if (op == "loot" && p->IsAlive())
        {
            std::list<Creature*> corpses;
            FindCreatureOptions opts;
            opts.IsAlive = FindCreatureAliveState::Dead;
            if (eff.int1 > 0)
                opts.CreatureId = uint32(eff.int1);
            p->GetCreatureListWithOptionsInGrid(corpses, 11.0f, opts);
            for (Creature* c : corpses)
            {
                Loot* loot = c ? c->GetLootForPlayer(p) : nullptr;
                if (!loot || (loot->isLooted() && loot->items.empty() && loot->gold == 0))
                    continue;
                ObjectGuid const ownerGuid = loot->GetOwnerGUID();
                for (uint8 slot = 0; slot < loot->items.size(); ++slot)
                {
                    NotNormalLootItem* ffaItem = nullptr;
                    LootItem* li = loot->LootItemInSlot(slot, p, &ffaItem);
                    if (!li || li->is_looted || li->is_blocked)
                        continue;
                    if (ffaItem && ffaItem->is_looted)
                        continue;
                    ItemPosCountVec dest;
                    if (p->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, li->itemid, li->count) == EQUIP_ERR_OK)
                        p->StoreLootItem(ownerGuid, slot, loot);
                }
                if (loot->gold > 0)
                {
                    p->ModifyMoney(loot->gold);
                    loot->gold = 0;
                }
                if (WorldSession* sess = p->GetSession())
                    sess->DoLootRelease(loot);
                else
                    p->SendLootRelease(c->GetGUID());
                break;
            }
            return;
        }
        if (op == "friend_invite" && !eff.str2.empty())
        {
            if (Player* target = ObjectAccessor::FindPlayerByName(eff.str2))
                if (p->GetSocial() && target->GetGUID() != p->GetGUID())
                {
                    ObjectGuid const acct_guid = target->GetSession() ? target->GetSession()->GetAccountGUID() : ObjectGuid::Empty;
                    p->GetSocial()->AddToSocialList(target->GetGUID(), acct_guid, SOCIAL_FLAG_FRIEND);
                }
            return;
        }
        if (op == "share_quest" && eff.uint2 > 0 && p->GetGroup() && p->GetSession())
        {
            if (p->CanShareQuest(eff.uint2))
            {
                WorldPacket raw(CMSG_PUSH_QUEST_TO_PARTY);
                WorldPackets::Quest::PushQuestToParty pkt(std::move(raw));
                pkt.QuestID = eff.uint2;
                p->GetSession()->HandlePushQuestToParty(pkt);
            }
            return;
        }
        return;
    }
}
#endif

class hodes_anima_world : public WorldScript
{
public:
    hodes_anima_world() : WorldScript("hodes_anima_world") { }

    void OnConfigLoad(bool reload) override
    {
        HodesAnima::Movement::ReloadConfig();
        HodesAnima::Runtime::ReloadConfig();
        HodesAnima::Transport::ReloadConfig();
        if (reload && HodesAnima::Runtime::IsRunning())
        {
            std::string summary;
            bool const ok = HodesAnima::Runtime::RequestReload(summary);
            TC_LOG_INFO("server.loading", "[HodesAnima][Python] Config reload -> {} ({})", ok ? "OK" : "FAIL", summary);
        }
    }

    void OnWorldInitialized() override
    {
        HodesAnima::Movement::ReloadConfig();
        HodesAnima::Runtime::ReloadConfig();
        HodesAnima::Transport::ReloadConfig();
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        Playerbot::BotMovement::RegisterRouteModifier(&HodesAnima::Movement::ApplyRouteVariation);
        Playerbot::BotMovement::RegisterJumpRateModifier(&HodesAnima::Movement::ModifyJumpRate);
        Playerbot::BotMovement::RegisterMovePauseHook(&HodesAnima::Movement::IsChatPaused);
        Playerbot::AnimaHooks::RegisterSocialObserveHook(&HodesAnima::Runtime::ObserveSocial);
        Playerbot::AnimaHooks::RegisterSocialDecisionHook(&HodesAnima::Runtime::DecideSocial);
        Playerbot::AnimaHooks::RegisterPartyRouteHook(&HodesAnima::Runtime::DecidePartyRoute);
        Playerbot::AnimaHooks::RegisterCombatRuleHook(&HodesAnima::Runtime::DecideCombatRule);
        Playerbot::AnimaHooks::RegisterHasActiveHook(&HodesAnima::Runtime::HasActiveHook);
        Playerbot::AnimaHooks::RegisterRequiredCapabilitiesHook(&HodesAnima::Runtime::RequiredCapabilities);
        Playerbot::AnimaHooks::RegisterTickDecisionHook(&HodesAnima::Runtime::DecideTick);
        Playerbot::AnimaHooks::RegisterWorldEventHook(&HodesAnima::Runtime::EmitWorldEvent);
        Playerbot::AnimaHooks::RegisterSessionLifecycleHook(&OnSessionLifecycleDispatch);
        Playerbot::AnimaHooks::RegisterBridgeEventRouteHook(&HodesAnima::Transport::RouteBridgeEvent);
        Playerbot::AnimaHooks::RegisterBridgeReplyDrainHook(&HodesAnima::Transport::DrainBridgeReplies);
        Playerbot::AnimaHooks::RegisterBridgeTransportAliveHook(&HodesAnima::Transport::IsBridgeTransportAlive);
#endif
        HodesAnima::Runtime::Start();
        HodesAnima::Transport::Start();
        TC_LOG_INFO("server.loading",
            "[HodesAnima] Module initialized (Movement.Enable={}, RoadLateralMaxYards={:.2f}, JumpPersonality={}, FaceOnChat={})",
            HodesAnima::Movement::IsEnabled(),
            HodesAnima::Movement::RoadLateralMaxYards(),
            HodesAnima::Movement::IsJumpPersonalityEnabled(),
            HodesAnima::Movement::IsFaceOnChatEnabled());
    }

    void OnUpdate(uint32 /*diff*/) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        std::vector<HodesAnima::Runtime::PendingWorldEffect> pending;
        HodesAnima::Runtime::DrainPendingEffects(pending);
        for (auto const& item : pending)
            ExecutePendingEffect(item);
#endif
    }

    void OnShutdown() override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        Playerbot::AnimaHooks::RegisterSocialObserveHook(nullptr);
        Playerbot::AnimaHooks::RegisterSocialDecisionHook(nullptr);
        Playerbot::AnimaHooks::RegisterPartyRouteHook(nullptr);
        Playerbot::AnimaHooks::RegisterCombatRuleHook(nullptr);
        Playerbot::AnimaHooks::RegisterHasActiveHook(nullptr);
        Playerbot::AnimaHooks::RegisterRequiredCapabilitiesHook(nullptr);
        Playerbot::AnimaHooks::RegisterTickDecisionHook(nullptr);
        Playerbot::AnimaHooks::RegisterWorldEventHook(nullptr);
        Playerbot::AnimaHooks::RegisterSessionLifecycleHook(nullptr);
        Playerbot::AnimaHooks::RegisterBridgeEventRouteHook(nullptr);
        Playerbot::AnimaHooks::RegisterBridgeReplyDrainHook(nullptr);
        Playerbot::AnimaHooks::RegisterBridgeTransportAliveHook(nullptr);
#endif
        HodesAnima::Transport::Shutdown();
        HodesAnima::State::SoulCache::ClearAll();
        HodesAnima::Runtime::Shutdown();
    }
};

class hodes_anima_player : public PlayerScript
{
public:
    hodes_anima_player() : PlayerScript("hodes_anima_player") { }

    void OnChat(Player* player, uint32 type, uint32 /*lang*/, std::string& msg) override
    {
        HodesAnima::Movement::OnPlayerSpoke(player, type, nullptr);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("social.chat_received"))
            return;
        auto ev = MakePlayerNotice("social.chat_received", player);
        ev.data_str.emplace_back("channel", "say");
        ev.data_str.emplace_back("sender", player->GetName());
        ev.data_str.emplace_back("text", msg);
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)msg;
#endif
    }

    void OnChat(Player* player, uint32 type, uint32 /*lang*/, std::string& msg, Player* receiver) override
    {
        HodesAnima::Movement::OnPlayerSpoke(player, type, receiver);
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!receiver || !HodesAnima::Runtime::HasActiveHook("social.chat_received"))
            return;
        auto ev = MakePlayerNotice("social.chat_received", receiver);
        ev.data_str.emplace_back("channel", "whisper");
        ev.data_str.emplace_back("sender", player ? player->GetName() : "");
        ev.data_str.emplace_back("text", msg);
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)msg;
#endif
    }

    void OnChat(Player* player, uint32 /*type*/, uint32 /*lang*/, std::string& msg, Group* /*group*/) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("social.chat_received"))
            return;
        auto ev = MakePlayerNotice("social.chat_received", player);
        ev.data_str.emplace_back("channel", "party");
        ev.data_str.emplace_back("sender", player->GetName());
        ev.data_str.emplace_back("text", msg);
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)msg;
#endif
    }

    void OnEnterCombat(Player* player, Unit* enemy) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("combat.enter"))
            return;
        auto ev = MakePlayerNotice("combat.enter", player);
        if (enemy)
        {
            ev.data_str.emplace_back("enemy", enemy->GetName());
            ev.data_int.emplace_back("enemy_entry", int64(enemy->GetEntry()));
        }
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)enemy;
#endif
    }

    void OnLeaveCombat(Player* player) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("combat.leave"))
            return;
        HodesAnima::Runtime::EmitWorldEvent(MakePlayerNotice("combat.leave", player));
#else
        (void)player;
#endif
    }

    void OnCreatureKill(Player* killer, Creature* killed) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!killer || !HodesAnima::Runtime::HasActiveHook("combat.creature_killed"))
            return;
        auto ev = MakePlayerNotice("combat.creature_killed", killer);
        if (killed)
        {
            ev.data_str.emplace_back("victim", killed->GetName());
            ev.data_int.emplace_back("victim_entry", int64(killed->GetEntry()));
        }
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)killer; (void)killed;
#endif
    }

    void OnPVPKill(Player* killer, Player* killed) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!killer || !HodesAnima::Runtime::HasActiveHook("combat.pvp_kill"))
            return;
        auto ev = MakePlayerNotice("combat.pvp_kill", killer);
        if (killed)
            ev.data_str.emplace_back("victim", killed->GetName());
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)killer; (void)killed;
#endif
    }

    void OnPlayerKilledByCreature(Creature* killer, Player* killed) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!killed || !HodesAnima::Runtime::HasActiveHook("life.died"))
            return;
        auto ev = MakePlayerNotice("life.died", killed);
        ev.data_str.emplace_back("cause", "creature");
        if (killer)
            ev.data_str.emplace_back("killer", killer->GetName());
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)killer; (void)killed;
#endif
    }

    void OnEnvironmentalDeath(Player* player, uint8 type) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("life.died"))
            return;
        auto ev = MakePlayerNotice("life.died", player);
        ev.data_str.emplace_back("cause", "environment");
        ev.data_int.emplace_back("env_type", int64(type));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)type;
#endif
    }

    void OnResurrect(Player* player) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("life.resurrected"))
            return;
        HodesAnima::Runtime::EmitWorldEvent(MakePlayerNotice("life.resurrected", player));
#else
        (void)player;
#endif
    }

    void OnLevelChanged(Player* player, uint8 oldLevel) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("life.level_up"))
            return;
        auto ev = MakePlayerNotice("life.level_up", player);
        ev.data_int.emplace_back("old_level", int64(oldLevel));
        ev.data_int.emplace_back("new_level", int64(player->GetLevel()));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)oldLevel;
#endif
    }

    void OnUpdateZone(Player* player, uint32 newZone, uint32 newArea) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("world.zone_changed"))
            return;
        auto ev = MakePlayerNotice("world.zone_changed", player);
        ev.data_int.emplace_back("zone_id", int64(newZone));
        ev.data_int.emplace_back("area_id", int64(newArea));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)newZone; (void)newArea;
#endif
    }

    void OnAreaTrigger(Player* player, AreaTriggerEntry const* trigger, bool entered) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !trigger || !HodesAnima::Runtime::HasActiveHook("world.area_trigger"))
            return;
        auto ev = MakePlayerNotice("world.area_trigger", player);
        ev.data_int.emplace_back("trigger_id", int64(trigger->ID));
        ev.data_int.emplace_back("entered", entered ? 1 : 0);
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)trigger; (void)entered;
#endif
    }

    void OnLootItem(Player* player, Item* item) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !item || !HodesAnima::Runtime::HasActiveHook("world.loot_item"))
            return;
        auto ev = MakePlayerNotice("world.loot_item", player);
        ev.data_int.emplace_back("item_entry", int64(item->GetEntry()));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)item;
#endif
    }

    void OnQuestStatusChange(Player* player, uint32 questId) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player)
            return;
        QuestStatus const st = player->GetQuestStatus(questId);
        char const* ev_name = nullptr;
        if (st == QUEST_STATUS_INCOMPLETE)
            ev_name = "quest.accepted";
        else if (st == QUEST_STATUS_COMPLETE || st == QUEST_STATUS_REWARDED)
            ev_name = "quest.completed";
        if (!ev_name || !HodesAnima::Runtime::HasActiveHook(ev_name))
            return;
        auto ev = MakePlayerNotice(ev_name, player);
        ev.data_int.emplace_back("quest_id", int64(questId));
        ev.data_int.emplace_back("status", int64(st));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)questId;
#endif
    }

    void OnQuestAbandon(Player* player, uint32 questId) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("quest.abandoned"))
            return;
        auto ev = MakePlayerNotice("quest.abandoned", player);
        ev.data_int.emplace_back("quest_id", int64(questId));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)questId;
#endif
    }

    void OnSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !spell || !HodesAnima::Runtime::HasActiveHook("spell.cast"))
            return;
        auto ev = MakePlayerNotice("spell.cast", player);
        ev.data_int.emplace_back("spell_id", int64(spell->GetSpellInfo()->Id));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)spell;
#endif
    }

    void OnLearnSpell(Player* player, uint32 spellId) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("spell.learned"))
            return;
        auto ev = MakePlayerNotice("spell.learned", player);
        ev.data_int.emplace_back("spell_id", int64(spellId));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)spellId;
#endif
    }

    void OnSkillChange(Player* player, uint32 skillId, uint16 oldValue, uint16 newValue) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("skill.changed"))
            return;
        auto ev = MakePlayerNotice("skill.changed", player);
        ev.data_int.emplace_back("skill_id", int64(skillId));
        ev.data_int.emplace_back("old_val", int64(oldValue));
        ev.data_int.emplace_back("new_val", int64(newValue));
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player; (void)skillId; (void)oldValue; (void)newValue;
#endif
    }

    void OnDuelRequest(Player* target, Player* challenger) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!target || !HodesAnima::Runtime::HasActiveHook("social.duel_requested"))
            return;
        auto ev = MakePlayerNotice("social.duel_requested", target);
        if (challenger)
            ev.data_str.emplace_back("challenger", challenger->GetName());
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)target; (void)challenger;
#endif
    }
};

class hodes_anima_group : public GroupScript
{
public:
    hodes_anima_group() : GroupScript("hodes_anima_group") { }

    void EmitForLeader(char const* event_name, Group* group, ObjectGuid subject = ObjectGuid::Empty)
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!group || !HodesAnima::Runtime::HasActiveHook(event_name))
            return;
        Player* leader = ObjectAccessor::FindPlayer(group->GetLeaderGUID());
        if (!leader)
            return;
        auto ev = MakePlayerNotice(event_name, leader);
        if (!subject.IsEmpty())
        {
            ev.data_int.emplace_back("subject_guid", int64(subject.GetCounter()));
            if (Player* sp = ObjectAccessor::FindPlayer(subject))
                ev.data_str.emplace_back("subject_name", sp->GetName());
        }
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)event_name; (void)group; (void)subject;
#endif
    }

    void OnInviteMember(Group* group, ObjectGuid guid) override { EmitForLeader("group.invited", group, guid); }
    void OnAddMember(Group* group, ObjectGuid guid) override    { EmitForLeader("group.member_joined", group, guid); }
    void OnRemoveMember(Group* group, ObjectGuid guid, RemoveMethod /*method*/, ObjectGuid /*kicker*/, char const* /*reason*/) override
    {
        EmitForLeader("group.member_left", group, guid);
    }
    void OnChangeLeader(Group* group, ObjectGuid newLeaderGuid, ObjectGuid /*oldLeaderGuid*/) override
    {
        EmitForLeader("group.leader_changed", group, newLeaderGuid);
    }
    void OnDisband(Group* group) override { EmitForLeader("group.disbanded", group); }
};

class hodes_anima_commandscript : public CommandScript
{
public:
    hodes_anima_commandscript() : CommandScript("hodes_anima_commandscript") { }

    std::span<ChatCommandBuilder const> GetCommands() const override
    {
        static ChatCommandTable planTable =
        {
            { "status", HandlePlanStatus, rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "cancel", HandlePlanCancel, rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "pause",  HandlePlanPause,  rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "resume", HandlePlanResume, rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
        };
        static ChatCommandTable subTable =
        {
            { "status",     HandleStatus,    rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "reload",     HandleReload,    rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "probe",      HandleProbe,     rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "selftest",   HandleSelfTest,  rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "grpc-probe", HandleGrpcProbe, rbac::RBAC_PERM_COMMAND_GM, Console::Yes },
            { "plan",       planTable },
        };
        static ChatCommandTable rootTable =
        {
            { "hodesanima", subTable },
        };
        return rootTable;
    }

    static bool HandleStatus(ChatHandler* handler)
    {
        auto const st = HodesAnima::Runtime::GetStats();
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima] python_built={} enabled={} running={} mode={} gen={} scripts={} handlers={} sub_hooks={} evals={} world_ev={} effects={} dropped={} errors={} reloads={} reload_fails={} probe={} sessions={}/{}",
            st.compiled_with_python ? 1 : 0,
            st.enabled ? 1 : 0,
            st.running ? 1 : 0,
            st.mode,
            st.generation,
            st.scripts,
            st.handlers,
            st.subscribed_hooks,
            st.evals,
            st.world_events,
            st.effects_queued,
            st.dropped_overflow,
            st.errors,
            st.reloads,
            st.reload_failures,
            st.startup_probe_ok ? "ok" : "fail",
            st.sessions_opened,
            st.sessions_closed));
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima] cache(hit/miss/exp)={}/{}/{} actions(veto/skip/intent/policy)={}/{}/{}/{} plans(act/ok/fail/can)={}/{}/{}/{} timeouts={} lat_us(p50/p95/p99)={}/{}/{}",
            st.hits,
            st.misses,
            st.expired,
            st.vetoes,
            st.skips,
            st.intents,
            st.policies,
            st.plans_active,
            st.plans_completed,
            st.plans_failed,
            st.plans_cancelled,
            st.sync_timeouts,
            st.p50_us,
            st.p95_us,
            st.p99_us));
        if (!st.last_error.empty())
            handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] last_error: {}", st.last_error));

        auto const gst = HodesAnima::Transport::GetStats();
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima][gRPC] built={} enabled={} connected={} mode={} srv_obs={} target={} proto=v{}.{} service={} sent/recv/ack/hb={}/{}/{}/{} ev(routed/shadow)={}/{} replies={} mut/dom/llm/lrep={}/{}/{}/{} plan(rx/can/rep)={}/{}/{} reconnects={} dropped={} errors={}",
            gst.compiled_with_grpc ? 1 : 0,
            gst.enabled ? 1 : 0,
            gst.connected ? 1 : 0,
            gst.transport_mode,
            gst.server_observe_only ? 1 : 0,
            gst.target,
            gst.protocol_major,
            gst.protocol_minor,
            gst.service_instance_id.empty() ? "-" : gst.service_instance_id,
            gst.envelopes_sent,
            gst.envelopes_received,
            gst.acks_received,
            gst.heartbeats_ok,
            gst.bridge_events_routed,
            gst.bridge_events_shadow,
            gst.bridge_replies_received,
            gst.soul_mutations_sent,
            gst.domain_events_received,
            gst.llm_requests_sent,
            gst.llm_replies_received,
            gst.plans_received,
            gst.plan_cancels_received,
            gst.plan_reports_sent,
            gst.reconnects,
            gst.dropped_overflow,
            gst.errors));
        if (!gst.last_error.empty())
            handler->SendSysMessage(Trinity::StringFormat("[HodesAnima][gRPC] last_error: {}", gst.last_error));

        auto const sst = HodesAnima::State::SoulCache::GetStats();
        handler->SendSysMessage(Trinity::StringFormat(
            "[HodesAnima][SoulCache] entries={} sessions={} hits={} misses={} exp={} upserts={} stale_rej={} inv={}",
            sst.entries,
            sst.active_sessions,
            sst.hits,
            sst.misses,
            sst.expired,
            sst.upserts,
            sst.stale_rejected,
            sst.invalidations));
        return true;
    }

    static bool HandleGrpcProbe(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Transport::SendProbeSnapshot(1u, "ProbeBot", summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandleReload(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RequestReload(summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandleProbe(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RunFixtureProbe(summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandleSelfTest(ChatHandler* handler)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::RunSelfTest(summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima] {}", summary));
        return ok;
    }

    static bool HandlePlanStatus(ChatHandler* handler, Optional<std::string> bot)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::ControlPlan("status", bot.value_or(""), summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima][Plan] {}", summary));
        return ok;
    }

    static bool HandlePlanCancel(ChatHandler* handler, std::string bot)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::ControlPlan("cancel", bot, summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima][Plan] {}", summary));
        return ok;
    }

    static bool HandlePlanPause(ChatHandler* handler, std::string bot)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::ControlPlan("pause", bot, summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima][Plan] {}", summary));
        return ok;
    }

    static bool HandlePlanResume(ChatHandler* handler, std::string bot)
    {
        std::string summary;
        bool const ok = HodesAnima::Runtime::ControlPlan("resume", bot, summary);
        handler->SendSysMessage(Trinity::StringFormat("[HodesAnima][Plan] {}", summary));
        return ok;
    }
};

} // namespace

void AddSC_hodes_anima()
{
    new hodes_anima_world();
    new hodes_anima_player();
    new hodes_anima_group();
    new hodes_anima_commandscript();
}
