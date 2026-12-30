#include "Movement/HodesAnimaMovement.h"
#include "Runtime/AnimaPythonRuntime.h"
#include "State/SoulCache.h"
#include "Transport/GrpcClient.h"

#include "Bag.h"
#include "Chat.h"
#include "ChatCommand.h"
#include "ChatPackets.h"
#include "Creature.h"
#include "DB2Stores.h"
#include "DB2Structure.h"
#include "GameObject.h"
#include "GameTime.h"
#include "Group.h"
#include "Guild.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "Loot.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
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
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <chrono>
#include <functional>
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
    if (opened && bot_name && bot_name[0] != '\0')
        HodesAnima::Runtime::UpdatePlayerMeta(bot_guid, bot_name, true);
    else if (!opened)
        HodesAnima::Runtime::RemovePlayerMeta(bot_guid);
    HodesAnima::Runtime::OnSessionLifecycle(bot_guid, account_id, is_pool_account, bot_name, opened);
    HodesAnima::Transport::NotifySessionLifecycle(bot_guid, account_id, is_pool_account, bot_name, opened);
}

std::string LocalizedZoneName(uint32 zone_id)
{
    if (AreaTableEntry const* ae = sAreaTableStore.LookupEntry(zone_id))
    {
        char const* loc = ae->AreaName[sWorld->GetDefaultDbcLocale()];
        if (loc && loc[0] != '\0')
            return loc;
        char const* en = ae->AreaName[LOCALE_enUS];
        if (en && en[0] != '\0')
            return en;
    }
    return {};
}

std::string LocalizedQuestTitleHodes(uint32 quest_id)
{
    Quest const* qt = sObjectMgr->GetQuestTemplate(quest_id);
    if (!qt)
        return {};
    std::string title = qt->GetLogTitle();
    if (QuestTemplateLocale const* ql = sObjectMgr->GetQuestLocale(quest_id))
        ObjectMgr::GetLocaleString(ql->LogTitle, sWorld->GetDefaultDbcLocale(), title);
    return title;
}

std::string LocalizedSpellNameHodes(SpellInfo const* si)
{
    if (!si || !si->SpellName)
        return {};
    char const* loc = (*si->SpellName)[sWorld->GetDefaultDbcLocale()];
    if (loc && loc[0] != '\0')
        return loc;
    char const* en = (*si->SpellName)[LOCALE_enUS];
    return en ? std::string(en) : std::string{};
}

std::string LocalizedSkillNameHodes(uint32 skill_id)
{
    if (SkillLineEntry const* sle = sSkillLineStore.LookupEntry(skill_id))
    {
        char const* loc = sle->DisplayName[sWorld->GetDefaultDbcLocale()];
        if (loc && loc[0] != '\0')
            return loc;
        char const* en = sle->DisplayName[LOCALE_enUS];
        if (en && en[0] != '\0')
            return en;
    }
    return {};
}

void RefreshGroupHumanFlag(Group* grp)
{
    if (!grp)
        return;
    bool has_human = false;
    for (GroupReference const& ref : grp->GetMembers())
    {
        Player const* m = ref.GetSource();
        if (m && m->IsInWorld() && !Playerbot::AnimaHooks::IsBotPlayer(m->GetGUID().GetCounter()))
        {
            has_human = true;
            break;
        }
    }
    HodesAnima::Runtime::UpdateGroupHumanFlag(grp->GetGUID().GetCounter(), has_human);
}

struct BotCombatStats
{
    uint32 started_ms = 0;
    uint32 max_hp = 1;
    int32 min_hp_pct = 100;
    uint64 total_damage_taken = 0;
    std::vector<uint64> attacker_guids;
    uint32 kills_in_combat = 0;
    bool was_in_danger = false;
    std::unordered_map<uint64, uint64> human_assist_dmg;
    uint64 saved_by_guid = 0;
    std::string saved_by_name;
    bool saved_by_is_bot = true;
    std::string saved_reason;
};

std::mutex g_combat_stats_mtx;
std::unordered_map<uint64, BotCombatStats> g_combat_stats;

std::mutex g_trade_snap_mtx;
std::unordered_map<uint64, Playerbot::AnimaHooks::TradeOfferSnapshot> g_last_trade_snap;

void OnTradeSnapshotDispatch(Playerbot::AnimaHooks::TradeOfferSnapshot const& snap)
{
    std::lock_guard<std::mutex> lk(g_trade_snap_mtx);
    if (g_last_trade_snap.size() > 2048)
        g_last_trade_snap.clear();
    g_last_trade_snap[snap.bot_guid] = snap;
}

void ClearBotCombatStats(uint64 bot_guid)
{
    std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
    g_combat_stats.erase(bot_guid);
}

void AddAttackerUnique(BotCombatStats& st, uint64 attacker_guid)
{
    if (attacker_guid == 0 || st.attacker_guids.size() >= 16)
        return;
    if (std::find(st.attacker_guids.begin(), st.attacker_guids.end(), attacker_guid) == st.attacker_guids.end())
        st.attacker_guids.push_back(attacker_guid);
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
    ev.data_str.emplace_back("gender", player->GetGender() == GENDER_FEMALE ? "female" : "male");
    return ev;
}

TextEmotes ResolveTextEmoteId(std::string const& name)
{
    if (name == "dance")    return TEXT_EMOTE_DANCE;
    if (name == "wave")     return TEXT_EMOTE_WAVE;
    if (name == "cheer")    return TEXT_EMOTE_CHEER;
    if (name == "laugh")    return TEXT_EMOTE_LAUGH;
    if (name == "bow")      return TEXT_EMOTE_BOW;
    if (name == "salute")   return TEXT_EMOTE_SALUTE;
    if (name == "cry")      return TEXT_EMOTE_CRY;
    if (name == "roar")     return TEXT_EMOTE_ROAR;
    if (name == "flex")     return TEXT_EMOTE_FLEX;
    if (name == "shy")      return TEXT_EMOTE_SHY;
    if (name == "applaud")  return TEXT_EMOTE_APPLAUD;
    if (name == "clap")     return TEXT_EMOTE_CLAP;
    if (name == "point")    return TEXT_EMOTE_POINT;
    if (name == "kneel")    return TEXT_EMOTE_KNEEL;
    if (name == "pray")     return TEXT_EMOTE_PRAY;
    if (name == "eat")      return TEXT_EMOTE_EAT;
    if (name == "drink")    return TEXT_EMOTE_DRINK;
    if (name == "sit")      return TEXT_EMOTE_SIT;
    if (name == "sleep")    return TEXT_EMOTE_SLEEP;
    if (name == "yawn")     return TEXT_EMOTE_YAWN;
    if (name == "tired")    return TEXT_EMOTE_TIRED;
    if (name == "bored")    return TEXT_EMOTE_BORED;
    if (name == "sigh")     return TEXT_EMOTE_SIGH;
    if (name == "shrug")    return TEXT_EMOTE_SHRUG;
    if (name == "ponder")   return TEXT_EMOTE_PONDER;
    if (name == "sing")     return TEXT_EMOTE_SING;
    if (name == "whistle")  return TEXT_EMOTE_WHISTLE;
    if (name == "train")    return TEXT_EMOTE_TRAIN;
    if (name == "joke")     return TEXT_EMOTE_JOKE;
    if (name == "chicken")  return TEXT_EMOTE_CHICKEN;
    if (name == "beg")      return TEXT_EMOTE_BEG;
    if (name == "rude")     return TEXT_EMOTE_RUDE;
    if (name == "wait")     return TEXT_EMOTE_WAIT;
    if (name == "hungry")   return TEXT_EMOTE_HUNGRY;
    if (name == "thirsty")  return TEXT_EMOTE_THIRSTY;
    if (name == "mourn")    return TEXT_EMOTE_MOURN;
    return TextEmotes(0);
}

Emote ResolveEmote(std::string const& name)
{
    if (name == "wave")     return EMOTE_ONESHOT_WAVE;
    if (name == "cheer")    return EMOTE_ONESHOT_CHEER;
    if (name == "laugh")    return EMOTE_ONESHOT_LAUGH;
    if (name == "bow")      return EMOTE_ONESHOT_BOW;
    if (name == "salute")   return EMOTE_ONESHOT_SALUTE;
    if (name == "cry")      return EMOTE_ONESHOT_CRY;
    if (name == "roar")     return EMOTE_ONESHOT_ROAR;
    if (name == "dance")    return EMOTE_STATE_DANCE;
    if (name == "yes" || name == "nod") return EMOTE_ONESHOT_YES;
    if (name == "no")       return EMOTE_ONESHOT_NO;
    if (name == "shrug" || name == "question" || name == "bored" || name == "ponder") return EMOTE_ONESHOT_QUESTION;
    if (name == "point")    return EMOTE_ONESHOT_POINT;
    if (name == "applaud" || name == "clap") return EMOTE_ONESHOT_APPLAUD;
    if (name == "rude" || name == "glare") return EMOTE_ONESHOT_RUDE;
    if (name == "flex")     return EMOTE_ONESHOT_FLEX;
    if (name == "thank" || name == "thanks") return EMOTE_ONESHOT_BOW;
    if (name == "eat")      return EMOTE_ONESHOT_EAT;
    if (name == "drink")    return EMOTE_ONESHOT_EAT;
    if (name == "kneel" || name == "pray") return EMOTE_ONESHOT_KNEEL;
    if (name == "sleep" || name == "yawn" || name == "tired") return EMOTE_STATE_SLEEP;
    if (name == "sit")      return EMOTE_STATE_SIT;
    if (name == "shy")      return EMOTE_ONESHOT_SHY;
    if (name == "beg")      return EMOTE_ONESHOT_BEG;
    if (name == "chicken")  return EMOTE_ONESHOT_CHICKEN;
    if (name == "shout" || name == "sing" || name == "whistle") return EMOTE_ONESHOT_SHOUT;
    if (name == "train")    return EMOTE_ONESHOT_TRAIN;
    if (name == "kiss")     return EMOTE_ONESHOT_KISS;
    return EMOTE_ONESHOT_NONE;
}

bool ResolveSafeNearPoint(Player* bot, WorldObject const* target, float radius, float& out_x, float& out_y, float& out_z)
{
    if (!target)
        return false;
    out_x = target->GetPositionX();
    out_y = target->GetPositionY();
    out_z = target->GetPositionZ();
    if (!bot || radius <= 0.1f)
        return true;

    float const base_angle = float(bot->GetGUID().GetCounter() % 360) * float(M_PI / 180.0);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        float const r = attempt == 0 ? radius : (radius * 0.5f);
        for (int i = 0; i < 8; ++i)
        {
            float const ang = base_angle + float(i) * float(M_PI / 4.0);
            float tx = 0.0f, ty = 0.0f, tz = 0.0f;
            target->GetNearPoint(bot, tx, ty, tz, r, ang);
            if (!target->IsWithinLOS(tx, ty, tz))
                continue;
            out_x = tx;
            out_y = ty;
            out_z = tz;
            return true;
        }
    }
    return true;
}

uint32 PickRoleSpell(Player* player, std::string const& role);

void EnrichPartyMeta(Playerbot::AnimaHooks::WorldEventNotice& ev, Player* player)
{
    if (!player)
        return;
    ev.data_int.emplace_back("timestamp_ms", int64(GameTime::GetGameTimeMS()));
    std::string const zname = LocalizedZoneName(player->GetZoneId());
    if (!zname.empty())
        ev.data_str.emplace_back("zone_name", zname);
    if (Group* grp = player->GetGroup())
    {
        ev.data_str.emplace_back("channel_hint", grp->isRaidGroup() ? "raid" : "party");
        uint32 total = 0;
        uint32 alive = 0;
        bool has_human = false;
        for (GroupReference const& ref : grp->GetMembers())
        {
            Player const* m = ref.GetSource();
            if (!m)
                continue;
            ++total;
            if (m->IsAlive())
                ++alive;
            if (m->IsInWorld() && !Playerbot::AnimaHooks::IsBotPlayer(m->GetGUID().GetCounter()))
                has_human = true;
        }
        uint64 const gid = grp->GetGUID().GetCounter();
        HodesAnima::Runtime::UpdateGroupHumanFlag(gid, has_human);
        ev.data_int.emplace_back("group_id", int64(gid));
        ev.data_int.emplace_back("party_has_human", has_human ? 1 : 0);
        ev.data_int.emplace_back("party_alive_count", int64(alive));
        ev.data_int.emplace_back("party_total_count", int64(total));
    }
    else
    {
        ev.data_str.emplace_back("channel_hint", "say");
        ev.data_int.emplace_back("group_id", 0);
        ev.data_int.emplace_back("party_has_human", 0);
        ev.data_int.emplace_back("party_alive_count", player->IsAlive() ? 1 : 0);
        ev.data_int.emplace_back("party_total_count", 1);
    }
}

void EmitToPartyBots(char const* event_name, Player* subject,
                     std::function<void(Playerbot::AnimaHooks::WorldEventNotice&, Player*)> const& fill)
{
    if (!subject || !subject->GetGroup() || !HodesAnima::Runtime::HasActiveHook(event_name))
        return;
    Group* grp = subject->GetGroup();
    uint32 total = 0;
    uint32 alive = 0;
    bool has_human = false;
    for (GroupReference const& ref : grp->GetMembers())
    {
        Player const* m = ref.GetSource();
        if (!m)
            continue;
        ++total;
        if (m->IsAlive())
            ++alive;
        if (m->IsInWorld() && !Playerbot::AnimaHooks::IsBotPlayer(m->GetGUID().GetCounter()))
            has_human = true;
    }
    uint64 const gid = grp->GetGUID().GetCounter();
    HodesAnima::Runtime::UpdateGroupHumanFlag(gid, has_human);

    uint64 const subject_guid = subject->GetGUID().GetCounter();
    bool const subject_is_bot = Playerbot::AnimaHooks::IsBotPlayer(subject_guid);
    std::string const subject_name = subject->GetName();
    std::string const subject_class = ClassSlug(subject->GetClass());
    std::string const zname = LocalizedZoneName(subject->GetZoneId());

    for (GroupReference const& ref : grp->GetMembers())
    {
        Player* m = ref.GetSource();
        if (!m || m == subject || !m->IsInWorld())
            continue;
        uint64 const m_guid = m->GetGUID().GetCounter();
        if (!Playerbot::AnimaHooks::IsBotPlayer(m_guid))
            continue;
        if (m->GetMap() != subject->GetMap() || !m->IsWithinDistInMap(subject, 80.0f))
            continue;
        auto ev = MakePlayerNotice(event_name, m);
        ev.data_int.emplace_back("group_id", int64(gid));
        ev.data_int.emplace_back("party_has_human", has_human ? 1 : 0);
        ev.data_int.emplace_back("party_alive_count", int64(alive));
        ev.data_int.emplace_back("party_total_count", int64(total));
        ev.data_int.emplace_back("subject_guid", int64(subject_guid));
        ev.data_int.emplace_back("subject_is_bot", subject_is_bot ? 1 : 0);
        ev.data_int.emplace_back("subject_level", int64(subject->GetLevel()));
        ev.data_str.emplace_back("subject_name", subject_name);
        ev.data_str.emplace_back("subject_class", subject_class);
        if (!zname.empty())
            ev.data_str.emplace_back("zone_name", zname);
        ev.data_int.emplace_back("bot_can_resurrect", PickRoleSpell(m, "resurrect") > 0 ? 1 : 0);
        ev.data_int.emplace_back("bot_is_alive", m->IsAlive() ? 1 : 0);
        if (fill)
            fill(ev, m);
        HodesAnima::Runtime::EmitWorldEvent(ev);
    }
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
        if (!p->IsAlive())
            return;
        if (!p->IsInCombat() && !p->IsInFlight())
            p->StopMoving();

        TextEmotes const te_id = !eff.str1.empty() ? ResolveTextEmoteId(eff.str1) : TextEmotes(0);
        if (te_id != TextEmotes(0))
        {
            if (EmotesTextEntry const* em = sEmotesTextStore.LookupEntry(te_id))
            {
                Emote const emote = static_cast<Emote>(em->EmoteID);
                switch (emote)
                {
                    case EMOTE_STATE_SIT:
                        if (!p->IsMounted() && !p->IsInCombat())
                            p->SetStandState(UNIT_STAND_STATE_SIT);
                        break;
                    case EMOTE_STATE_SLEEP:
                        if (!p->IsMounted() && !p->IsInCombat())
                            p->SetStandState(UNIT_STAND_STATE_SLEEP);
                        break;
                    case EMOTE_STATE_KNEEL:
                        if (!p->IsMounted() && !p->IsInCombat())
                            p->SetStandState(UNIT_STAND_STATE_KNEEL);
                        break;
                    case EMOTE_STATE_DANCE:
                    case EMOTE_STATE_READ:
                    case EMOTE_STATE_LEAN:
                        p->SetEmoteState(emote);
                        break;
                    case EMOTE_ONESHOT_NONE:
                        break;
                    default:
                        p->HandleEmoteCommand(emote);
                        break;
                }
                if (eff.str2.empty())
                {
                    WorldPackets::Chat::STextEmote textEmote;
                    textEmote.SourceGUID = p->GetGUID();
                    textEmote.SourceAccountGUID = p->GetSession() ? p->GetSession()->GetAccountGUID() : ObjectGuid::Empty;
                    textEmote.TargetGUID = ObjectGuid::Empty;
                    textEmote.EmoteID = te_id;
                    textEmote.SoundIndex = 0;
                    p->SendMessageToSetInRange(textEmote.Write(), sWorld->getFloatConfig(CONFIG_LISTEN_RANGE_TEXTEMOTE), true);
                }
                else
                    p->TextEmote(eff.str2);
                return;
            }
        }

        Emote const em = !eff.str1.empty() ? ResolveEmote(eff.str1) : EMOTE_ONESHOT_NONE;
        if (em != EMOTE_ONESHOT_NONE)
            p->HandleEmoteCommand(em);
        if (!eff.str2.empty())
            p->TextEmote(eff.str2);
        else if (em == EMOTE_ONESHOT_NONE && !eff.str1.empty())
            p->TextEmote(eff.str1);
        return;
    }

    if (eff.kind == "sit")
    {
        if (p->IsAlive() && !p->IsInCombat())
        {
            p->StopMoving();
            p->SetStandState(UNIT_STAND_STATE_SIT);
        }
        return;
    }

    if (eff.kind == "stand")
    {
        if (p->IsAlive())
            p->SetStandState(UNIT_STAND_STATE_STAND);
        return;
    }

    if (eff.kind == "jump")
    {
        if (p->IsAlive() && !p->IsInWater() && !p->IsInFlight())
        {
            p->SetEmoteState(EMOTE_ONESHOT_NONE);
            if (p->GetStandState() != UNIT_STAND_STATE_STAND)
                p->SetStandState(UNIT_STAND_STATE_STAND);
            Position dest = p->GetPosition();
            float const fwd = std::clamp(eff.num1 > 0.35f ? eff.num1 : 0.6f, 0.35f, 6.0f);
            float dx = dest.GetPositionX(), dy = dest.GetPositionY(), dz = dest.GetPositionZ();
            p->GetNearPoint(p, dx, dy, dz, fwd, p->GetOrientation());
            if (p->IsWithinLOS(dx, dy, dz))
                dest.Relocate(dx, dy, dz, p->GetOrientation());
            p->GetMotionMaster()->MoveJump(0, dest, fwd > 1.0f ? 7.0f : 3.5f, 1.8f, 2.5f);
        }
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
        else if (eff.str1 == "guild")
        {
            if (Guild* guild = p->GetGuild())
                guild->BroadcastToGuild(p->GetSession(), false, eff.str2, LANG_UNIVERSAL);
            else
                p->Say(eff.str2, LANG_UNIVERSAL);
        }
        else if (eff.str1 == "raid")
        {
            if (Group* grp = p->GetGroup(); grp && grp->isRaidGroup())
            {
                WorldPackets::Chat::Chat chatPacket;
                chatPacket.Initialize(grp->IsLeader(p->GetGUID()) ? CHAT_MSG_RAID_LEADER : CHAT_MSG_RAID, LANG_UNIVERSAL, p, nullptr, eff.str2);
                grp->BroadcastPacket(chatPacket.Write(), false);
            }
            else if (Group* grp = p->GetGroup())
            {
                WorldPackets::Chat::Chat chatPacket;
                chatPacket.Initialize(grp->IsLeader(p->GetGUID()) ? CHAT_MSG_PARTY_LEADER : CHAT_MSG_PARTY, LANG_UNIVERSAL, p, nullptr, eff.str2);
                grp->BroadcastPacket(chatPacket.Write(), false, grp->GetMemberGroup(p->GetGUID()));
            }
            else
                p->Say(eff.str2, LANG_UNIVERSAL);
        }
        else if (eff.str1 == "party")
        {
            if (Group* grp = p->GetGroup())
            {
                WorldPackets::Chat::Chat chatPacket;
                chatPacket.Initialize(grp->IsLeader(p->GetGUID()) ? CHAT_MSG_PARTY_LEADER : CHAT_MSG_PARTY, LANG_UNIVERSAL, p, nullptr, eff.str2);
                grp->BroadcastPacket(chatPacket.Write(), false, grp->GetMemberGroup(p->GetGUID()));
            }
            else
                p->Say(eff.str2, LANG_UNIVERSAL);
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
        if (!eff.str4.empty() && (op == "follow" || op == "travel_to_player" || op == "stay" || op == "free_mode" ||
            op == "hold" || op == "resume" || op == "summon" || op == "set_party_mode" ||
            op == "set_stance" || op == "set_follow_distance" || op == "set_formation" ||
            op == "set_spacing" || op == "set_aoe" || op == "set_gather" ||
            op == "native_order" || op == "set_role" || op == "set_loot" || op == "set_combat_strategy" || op == "set_crowd_control" || op == "set_dungeon_lead" || op == "set_focus_heal" || op == "set_gear_mode" || op == "set_spec" || op == "assign_marker" || op == "set_tank_marker" || op == "place_formation"))
        {
            bool traveling = false;
            bool const ok = Playerbot::AnimaHooks::ApplyPlanControl(item.bot_guid, eff.str4, op, eff.str2, eff.num1, eff.flag2, traveling);
            auto ev = MakePlayerNotice("plan.control_result", p);
            ev.data_str.emplace_back("operation_id", eff.str3);
            ev.data_int.emplace_back("ok", ok ? 1 : 0);
            ev.data_int.emplace_back("traveling", traveling ? 1 : 0);
            if (Player* caller = ObjectAccessor::FindPlayerByName(eff.str4))
                ev.data_int.emplace_back("caller_guid", int64(caller->GetGUID().GetCounter()));
            if (!ok)
                ev.data_str.emplace_back("reason", "control_refused");
            HodesAnima::Runtime::EmitWorldEvent(ev);
            return;
        }
        if (op == "move_to_player" || op == "follow")
        {
            Player* target = !eff.str2.empty() ? ObjectAccessor::FindPlayerByName(eff.str2) : nullptr;
            if (!target && eff.uint1 > 0)
                target = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(eff.uint1));
            if (target && target->GetMap() == p->GetMap() && p->IsAlive())
            {
                if (op == "follow")
                    p->GetMotionMaster()->MoveFollow(target, eff.num1 > 0.1f ? eff.num1 : 3.0f, float(M_PI));
                else
                {
                    float tx = 0.0f, ty = 0.0f, tz = 0.0f;
                    ResolveSafeNearPoint(p, target, eff.num1, tx, ty, tz);
                    p->GetMotionMaster()->MovePoint(0, tx, ty, tz, true);
                }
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
            {
                float tx = 0.0f, ty = 0.0f, tz = 0.0f;
                ResolveSafeNearPoint(p, u, eff.num1, tx, ty, tz);
                p->GetMotionMaster()->MovePoint(0, tx, ty, tz, true);
            }
            return;
        }
        if (op == "sit")
        {
            if (p->IsAlive() && !p->IsInCombat())
            {
                p->StopMoving();
                p->SetStandState(UNIT_STAND_STATE_SIT);
            }
            return;
        }
        if (op == "stand")
        {
            if (p->IsAlive())
                p->SetStandState(UNIT_STAND_STATE_STAND);
            return;
        }
        if (op == "attack_mob")
        {
            if (!p->IsAlive() || p->IsInCombat() || !p->GetMap() || p->GetMap()->Instanceable())
                return;
            std::list<Creature*> mobs;
            FindCreatureOptions opts;
            opts.IsAlive = FindCreatureAliveState::Alive;
            p->GetCreatureListWithOptionsInGrid(mobs, 18.0f, opts);
            Creature* best = nullptr;
            float best_d = 19.0f;
            for (Creature* c : mobs)
            {
                if (!c || c->IsElite() || c->IsCivilian())
                    continue;
                if (c->GetLevel() > p->GetLevel() + 1)
                    continue;
                if (!p->IsValidAttackTarget(c))
                    continue;
                if (eff.int1 > 0 && c->GetEntry() == uint32(eff.int1))
                {
                    best = c;
                    break;
                }
                float const d = p->GetDistance(c);
                if (d < best_d)
                {
                    best_d = d;
                    best = c;
                }
            }
            if (best)
            {
                p->SetEmoteState(EMOTE_ONESHOT_NONE);
                if (p->GetStandState() != UNIT_STAND_STATE_STAND)
                    p->SetStandState(UNIT_STAND_STATE_STAND);
                p->Attack(best, true);
                p->GetMotionMaster()->MoveChase(best);
            }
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
        if (op == "sync_quest_chain" && eff.uint2 > 0 && p->IsAlive())
        {
            if (!eff.json_payload.empty())
            {
                std::stringstream ss(eff.json_payload);
                std::string tok;
                while (std::getline(ss, tok, ','))
                {
                    if (tok.empty()) continue;
                    uint32 const pid = uint32(std::strtoul(tok.c_str(), nullptr, 10));
                    if (pid > 0 && p->GetQuestStatus(pid) != QUEST_STATUS_REWARDED)
                        p->SetQuestStatus(pid, QUEST_STATUS_REWARDED);
                }
            }
            if (Quest const* q = sObjectMgr->GetQuestTemplate(eff.uint2))
            {
                if (p->GetQuestStatus(eff.uint2) == QUEST_STATUS_NONE && p->CanAddQuest(q, false))
                    p->AddQuestAndCheckCompletion(q, p);
            }
            return;
        }
        if (op == "apply_progression" && eff.int1 > 0 && p->IsAlive())
        {
            uint8 const target_lvl = uint8(std::clamp(eff.int1, 1, 60));
            if (target_lvl > p->GetLevel())
            {
                p->GiveLevel(target_lvl);
                p->InitTalentForLevel();
                p->LearnDefaultSkills();
            }
            if (!eff.json_payload.empty())
            {
                std::stringstream ss(eff.json_payload);
                std::string tok;
                while (std::getline(ss, tok, ','))
                {
                    if (tok.empty()) continue;
                    uint32 const qid = uint32(std::strtoul(tok.c_str(), nullptr, 10));
                    if (qid > 0 && p->GetQuestStatus(qid) != QUEST_STATUS_REWARDED)
                        p->SetQuestStatus(qid, QUEST_STATUS_REWARDED);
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
        Playerbot::AnimaHooks::RegisterTradeSnapshotHook(&OnTradeSnapshotDispatch);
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
        Playerbot::AnimaHooks::RegisterTradeSnapshotHook(nullptr);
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

    void OnChat(Player* player, uint32 /*type*/, uint32 /*lang*/, std::string& msg, Guild* guild) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !guild || msg.empty())
            return;
        if (msg.front() == ';' || msg.front() == '.' || msg.front() == '/')
            return;
        Playerbot::AnimaHooks::NoteRecentChatBridge(
            "guild:" + std::to_string(guild->GetId()), player->GetName(), msg);
#else
        (void)player; (void)msg; (void)guild;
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

    void OnLogin(Player* player, bool /*firstLogin*/) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player)
            return;
        uint64 const guid = player->GetGUID().GetCounter();
        bool const is_bot = Playerbot::AnimaHooks::IsBotPlayer(guid);
        HodesAnima::Runtime::UpdatePlayerMeta(guid, player->GetName(), is_bot);
        if (Group* grp = player->GetGroup())
            RefreshGroupHumanFlag(grp);
#else
        (void)player;
#endif
    }

    void OnLogout(Player* player) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player)
            return;
        uint64 const guid = player->GetGUID().GetCounter();
        HodesAnima::Runtime::RemovePlayerMeta(guid);
        ClearBotCombatStats(guid);
        {
            std::lock_guard<std::mutex> lk(g_trade_snap_mtx);
            g_last_trade_snap.erase(guid);
        }
#else
        (void)player;
#endif
    }

    void OnEnterCombat(Player* player, Unit* enemy) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player)
            return;
        uint64 const guid = player->GetGUID().GetCounter();
        if (Playerbot::AnimaHooks::IsBotPlayer(guid) && HodesAnima::Runtime::HasActiveHook("combat.leave"))
        {
            std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
            if (g_combat_stats.size() > 4096)
                g_combat_stats.clear();
            auto& st = g_combat_stats[guid];
            if (st.started_ms == 0)
            {
                st.started_ms = GameTime::GetGameTimeMS();
                st.max_hp = std::max<uint32>(1u, player->GetMaxHealth());
                st.min_hp_pct = int32((int64(player->GetHealth()) * 100) / st.max_hp);
            }
            if (enemy)
                AddAttackerUnique(st, enemy->GetGUID().GetCounter());
            st.was_in_danger = st.was_in_danger || st.min_hp_pct <= 30 || st.attacker_guids.size() >= 2;
        }
        if (!HodesAnima::Runtime::HasActiveHook("combat.enter"))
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
        if (!player)
            return;
        uint64 const guid = player->GetGUID().GetCounter();
        BotCombatStats st;
        bool had_stats = false;
        {
            std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
            auto it = g_combat_stats.find(guid);
            if (it != g_combat_stats.end())
            {
                st = std::move(it->second);
                g_combat_stats.erase(it);
                had_stats = true;
            }
        }
        if (!HodesAnima::Runtime::HasActiveHook("combat.leave"))
            return;
        auto ev = MakePlayerNotice("combat.leave", player);
        EnrichPartyMeta(ev, player);
        if (had_stats && st.started_ms > 0)
        {
            uint32 const now_ms = GameTime::GetGameTimeMS();
            uint32 const dur_s = (now_ms >= st.started_ms) ? (now_ms - st.started_ms) / 1000u : 0u;
            int64 const dmg_pct = st.max_hp > 0 ? int64((st.total_damage_taken * 100u) / st.max_hp) : 0;
            ev.data_int.emplace_back("combat_duration_s", int64(dur_s));
            ev.data_int.emplace_back("distinct_enemies", int64(st.attacker_guids.size()));
            ev.data_int.emplace_back("kills_in_combat", int64(st.kills_in_combat));
            ev.data_int.emplace_back("damage_taken_pct", dmg_pct);
            ev.data_int.emplace_back("min_hp_pct", int64(st.min_hp_pct));
            ev.data_int.emplace_back("was_in_danger", st.was_in_danger ? 1 : 0);
            if (st.saved_by_guid != 0 && !st.saved_by_name.empty())
            {
                ev.data_int.emplace_back("saved_by_guid", int64(st.saved_by_guid));
                ev.data_str.emplace_back("saved_by_name", st.saved_by_name);
                ev.data_int.emplace_back("saved_by_is_bot", st.saved_by_is_bot ? 1 : 0);
                ev.data_str.emplace_back("saved_reason", st.saved_reason);
                Player* savior = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(st.saved_by_guid));
                if (savior && savior->IsInWorld() && savior->GetMap() == player->GetMap())
                {
                    float const d = player->GetDistance(savior);
                    ev.data_int.emplace_back("saved_by_distance_yd", int64(d));
                    ev.data_int.emplace_back("saved_by_nearby", d <= 35.0f ? 1 : 0);
                }
                else
                {
                    ev.data_int.emplace_back("saved_by_distance_yd", -1);
                    ev.data_int.emplace_back("saved_by_nearby", 0);
                }
            }
        }
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player;
#endif
    }

    void OnCreatureKill(Player* killer, Creature* killed) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!killer)
            return;
        uint64 const killer_guid = killer->GetGUID().GetCounter();
        bool const killer_is_bot = Playerbot::AnimaHooks::IsBotPlayer(killer_guid);
        if (killed && HodesAnima::Runtime::HasActiveHook("combat.leave"))
        {
            uint64 const killed_guid = killed->GetGUID().GetCounter();
            std::vector<uint64> bump_guids;
            if (killer_is_bot)
                bump_guids.push_back(killer_guid);
            if (Group* grp = killer->GetGroup())
            {
                for (GroupReference const& ref : grp->GetMembers())
                {
                    Player* m = ref.GetSource();
                    if (!m || m == killer || !m->IsInWorld() || !m->IsInCombat())
                        continue;
                    uint64 const mg = m->GetGUID().GetCounter();
                    if (Playerbot::AnimaHooks::IsBotPlayer(mg) && m->GetMap() == killer->GetMap() && m->IsWithinDistInMap(killer, 60.0f))
                        bump_guids.push_back(mg);
                }
            }
            Unit* victim_target = killed->GetVictim();
            uint64 const victim_target_guid = (victim_target && victim_target->IsPlayer()) ? victim_target->GetGUID().GetCounter() : 0u;
            std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
            for (uint64 g : bump_guids)
            {
                if (auto it = g_combat_stats.find(g); it != g_combat_stats.end())
                    it->second.kills_in_combat += 1;
            }
            if (!killer_is_bot)
            {
                for (auto& [bot_guid, st] : g_combat_stats)
                {
                    if (!st.was_in_danger)
                        continue;
                    bool relevant = (bot_guid == victim_target_guid);
                    if (!relevant)
                        relevant = std::find(st.attacker_guids.begin(), st.attacker_guids.end(), killed_guid) != st.attacker_guids.end();
                    if (!relevant)
                        continue;
                    Player* bp = ObjectAccessor::FindPlayer(ObjectGuid::Create<HighGuid::Player>(bot_guid));
                    if (!bp || !bp->IsInWorld() || bp->GetMap() != killer->GetMap() || !bp->IsWithinDistInMap(killer, 45.0f))
                        continue;
                    if (st.saved_reason != "heal")
                    {
                        st.saved_by_guid = killer_guid;
                        st.saved_by_name = killer->GetName();
                        st.saved_by_is_bot = false;
                        st.saved_reason = "kill";
                    }
                }
            }
        }
        if (!HodesAnima::Runtime::HasActiveHook("combat.creature_killed"))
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
        if (killed)
        {
            ClearBotCombatStats(killed->GetGUID().GetCounter());
            if (HodesAnima::Runtime::HasActiveHook("life.died") &&
                Playerbot::AnimaHooks::IsBotPlayer(killed->GetGUID().GetCounter()))
            {
                auto ev = MakePlayerNotice("life.died", killed);
                ev.data_str.emplace_back("cause", "pvp");
                if (killer)
                    ev.data_str.emplace_back("killer", killer->GetName());
                EnrichPartyMeta(ev, killed);
                HodesAnima::Runtime::EmitWorldEvent(ev);
            }
            EmitToPartyBots("party.member_died", killed, [&](Playerbot::AnimaHooks::WorldEventNotice& ev, Player*) {
                ev.data_str.emplace_back("cause", "pvp");
                if (killer)
                    ev.data_str.emplace_back("killer", killer->GetName());
            });
        }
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
        if (!killed)
            return;
        ClearBotCombatStats(killed->GetGUID().GetCounter());
        if (HodesAnima::Runtime::HasActiveHook("life.died") &&
            Playerbot::AnimaHooks::IsBotPlayer(killed->GetGUID().GetCounter()))
        {
            auto ev = MakePlayerNotice("life.died", killed);
            ev.data_str.emplace_back("cause", "creature");
            if (killer)
            {
                ev.data_str.emplace_back("killer", killer->GetName());
                ev.data_int.emplace_back("killer_is_elite", (killer->IsElite() || killer->isWorldBoss()) ? 1 : 0);
            }
            EnrichPartyMeta(ev, killed);
            HodesAnima::Runtime::EmitWorldEvent(ev);
        }
        EmitToPartyBots("party.member_died", killed, [&](Playerbot::AnimaHooks::WorldEventNotice& ev, Player*) {
            ev.data_str.emplace_back("cause", "creature");
            if (killer)
            {
                ev.data_str.emplace_back("killer", killer->GetName());
                ev.data_int.emplace_back("killer_is_elite", (killer->IsElite() || killer->isWorldBoss()) ? 1 : 0);
            }
        });
#else
        (void)killer; (void)killed;
#endif
    }

    void OnEnvironmentalDeath(Player* player, uint8 type) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player)
            return;
        ClearBotCombatStats(player->GetGUID().GetCounter());
        if (HodesAnima::Runtime::HasActiveHook("life.died") &&
            Playerbot::AnimaHooks::IsBotPlayer(player->GetGUID().GetCounter()))
        {
            auto ev = MakePlayerNotice("life.died", player);
            ev.data_str.emplace_back("cause", "environment");
            ev.data_int.emplace_back("env_type", int64(type));
            EnrichPartyMeta(ev, player);
            HodesAnima::Runtime::EmitWorldEvent(ev);
        }
        EmitToPartyBots("party.member_died", player, [&](Playerbot::AnimaHooks::WorldEventNotice& ev, Player*) {
            ev.data_str.emplace_back("cause", "environment");
            ev.data_int.emplace_back("env_type", int64(type));
        });
#else
        (void)player; (void)type;
#endif
    }

    void OnResurrect(Player* player) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !HodesAnima::Runtime::HasActiveHook("life.resurrected"))
            return;
        auto ev = MakePlayerNotice("life.resurrected", player);
        EnrichPartyMeta(ev, player);
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)player;
#endif
    }

    void OnLevelChanged(Player* player, uint8 oldLevel) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player)
            return;
        if (HodesAnima::Runtime::HasActiveHook("life.level_up"))
        {
            auto ev = MakePlayerNotice("life.level_up", player);
            ev.data_int.emplace_back("old_level", int64(oldLevel));
            ev.data_int.emplace_back("new_level", int64(player->GetLevel()));
            EnrichPartyMeta(ev, player);
            HodesAnima::Runtime::EmitWorldEvent(ev);
        }
        EmitToPartyBots("party.member_level_up", player, [&](Playerbot::AnimaHooks::WorldEventNotice& ev, Player*) {
            ev.data_int.emplace_back("old_level", int64(oldLevel));
            ev.data_int.emplace_back("new_level", int64(player->GetLevel()));
        });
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
        if (!player || !item)
            return;
        ItemTemplate const* tmpl = item->GetTemplate();
        uint32 const quality = tmpl ? uint32(tmpl->GetQuality()) : 0u;
        uint32 const item_class = tmpl ? uint32(tmpl->GetClass()) : 0u;
        std::string const item_name = tmpl ? tmpl->GetName(sWorld->GetDefaultDbcLocale()) : std::string{};
        if (HodesAnima::Runtime::HasActiveHook("world.loot_item"))
        {
            auto ev = MakePlayerNotice("world.loot_item", player);
            ev.data_int.emplace_back("item_entry", int64(item->GetEntry()));
            ev.data_int.emplace_back("item_quality", int64(quality));
            ev.data_int.emplace_back("item_class", int64(item_class));
            if (!item_name.empty())
                ev.data_str.emplace_back("item_name", item_name);
            EnrichPartyMeta(ev, player);
            HodesAnima::Runtime::EmitWorldEvent(ev);
        }
        if (quality >= ITEM_QUALITY_UNCOMMON && player->GetGroup())
        {
            EmitToPartyBots("party.member_loot_rare", player, [&](Playerbot::AnimaHooks::WorldEventNotice& ev, Player*) {
                ev.data_int.emplace_back("item_entry", int64(item->GetEntry()));
                ev.data_int.emplace_back("item_quality", int64(quality));
                ev.data_int.emplace_back("item_class", int64(item_class));
                if (!item_name.empty())
                    ev.data_str.emplace_back("item_name", item_name);
            });
        }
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
        if (Quest const* q = sObjectMgr->GetQuestTemplate(questId))
            ev.data_int.emplace_back("quest_level", int64(q->GetClassicQuestLevel()));
        std::string const qtitle = LocalizedQuestTitleHodes(questId);
        if (!qtitle.empty())
            ev.data_str.emplace_back("quest_title", qtitle);
        ev.data_int.emplace_back("shareable", (st == QUEST_STATUS_INCOMPLETE && player->CanShareQuest(questId)) ? 1 : 0);
        EnrichPartyMeta(ev, player);
        HodesAnima::Runtime::EmitWorldEvent(ev);
        if (st == QUEST_STATUS_INCOMPLETE && HodesAnima::Runtime::HasActiveHook("quest.party_accepted"))
        {
            if (Group* grp = player->GetGroup())
            {
                for (GroupReference const& itr : grp->GetMembers())
                {
                    Player* member = itr.GetSource();
                    if (!member || member == player || !member->IsInWorld() || !member->IsAlive())
                        continue;
                    if (member->GetZoneId() != player->GetZoneId())
                        continue;
                    auto pev = MakePlayerNotice("quest.party_accepted", member);
                    pev.data_int.emplace_back("quest_id", int64(questId));
                    pev.data_int.emplace_back("human_level", int64(player->GetLevel()));
                    pev.data_str.emplace_back("human_name", player->GetName());
                    HodesAnima::Runtime::EmitWorldEvent(pev);
                }
            }
        }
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
        if (SpellInfo const* si = sSpellMgr->GetSpellInfo(spellId, DIFFICULTY_NONE))
        {
            std::string const sname = LocalizedSpellNameHodes(si);
            if (!sname.empty())
                ev.data_str.emplace_back("spell_name", sname);
            ev.data_int.emplace_back("is_passive", si->IsPassive() ? 1 : 0);
        }
        EnrichPartyMeta(ev, player);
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
        std::string const skname = LocalizedSkillNameHodes(skillId);
        if (!skname.empty())
            ev.data_str.emplace_back("skill_name", skname);
        EnrichPartyMeta(ev, player);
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
        {
            ev.data_str.emplace_back("challenger", challenger->GetName());
            ev.data_int.emplace_back("challenger_is_bot", Playerbot::AnimaHooks::IsBotPlayer(challenger->GetGUID().GetCounter()) ? 1 : 0);
            ev.data_int.emplace_back("challenger_level", int64(challenger->GetLevel()));
        }
        EnrichPartyMeta(ev, target);
        HodesAnima::Runtime::EmitWorldEvent(ev);
#else
        (void)target; (void)challenger;
#endif
    }

    void OnDuelEnd(Player* winner, Player* loser, DuelCompleteType type) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!HodesAnima::Runtime::HasActiveHook("social.duel_ended"))
            return;
        auto emit_side = [&](Player* self, Player* opp, bool won) {
            if (!self || !Playerbot::AnimaHooks::IsBotPlayer(self->GetGUID().GetCounter()))
                return;
            auto ev = MakePlayerNotice("social.duel_ended", self);
            ev.data_int.emplace_back("won", won ? 1 : 0);
            ev.data_int.emplace_back("duel_type", int64(type));
            if (opp)
            {
                ev.data_str.emplace_back("opponent_name", opp->GetName());
                ev.data_int.emplace_back("opponent_is_bot", Playerbot::AnimaHooks::IsBotPlayer(opp->GetGUID().GetCounter()) ? 1 : 0);
            }
            EnrichPartyMeta(ev, self);
            HodesAnima::Runtime::EmitWorldEvent(ev);
        };
        emit_side(winner, loser, true);
        emit_side(loser, winner, false);
#else
        (void)winner; (void)loser; (void)type;
#endif
    }

    void OnTradePreComplete(Player* player, Player* trader) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !trader || !HodesAnima::Runtime::HasActiveHook("trade.item_received"))
            return;
        auto capture_side = [&](Player* bot, Player* partner) {
            uint64 const bguid = bot->GetGUID().GetCounter();
            uint64 const pguid = partner->GetGUID().GetCounter();
            if (!Playerbot::AnimaHooks::IsBotPlayer(bguid))
                return;
            TradeData* mine = bot->GetTradeData();
            TradeData* his = partner->GetTradeData();
            if (!mine || !his)
                return;
            Playerbot::AnimaHooks::TradeOfferSnapshot snap;
            snap.bot_guid = bguid;
            snap.partner_guid = pguid;
            snap.copper_received = his->GetMoney();
            snap.copper_given = mine->GetMoney();
            for (uint8 i = 0; i < TRADE_SLOT_TRADED_COUNT; ++i)
            {
                if (Item* it = his->GetItem(TradeSlots(i)))
                {
                    if (ItemTemplate const* t = it->GetTemplate())
                    {
                        snap.max_quality_received = std::max(snap.max_quality_received, uint32(t->GetQuality()));
                        std::string label = t->GetName(LOCALE_enUS);
                        if (label.empty())
                            label = "item#" + std::to_string(t->GetId());
                        if (it->GetCount() > 1)
                            label += " x" + std::to_string(it->GetCount());
                        snap.items_received.push_back(std::move(label));
                    }
                }
                if (Item* it = mine->GetItem(TradeSlots(i)))
                {
                    if (ItemTemplate const* t = it->GetTemplate())
                    {
                        std::string label = t->GetName(LOCALE_enUS);
                        if (label.empty())
                            label = "item#" + std::to_string(t->GetId());
                        if (it->GetCount() > 1)
                            label += " x" + std::to_string(it->GetCount());
                        snap.items_given.push_back(std::move(label));
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lk(g_trade_snap_mtx);
                auto it = g_last_trade_snap.find(bguid);
                if (it != g_last_trade_snap.end() && it->second.partner_guid == pguid)
                    snap.has_upgrade = it->second.has_upgrade;
                if (g_last_trade_snap.size() > 2048)
                    g_last_trade_snap.clear();
                g_last_trade_snap[bguid] = std::move(snap);
            }
        };
        capture_side(player, trader);
        capture_side(trader, player);
#else
        (void)player; (void)trader;
#endif
    }

    void OnTradeCompleted(Player* player, Player* trader) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (!player || !trader || !HodesAnima::Runtime::HasActiveHook("trade.item_received"))
            return;
        auto emit_for_bot = [&](Player* bot, Player* partner) {
            uint64 const bguid = bot->GetGUID().GetCounter();
            uint64 const pguid = partner->GetGUID().GetCounter();
            if (!Playerbot::AnimaHooks::IsBotPlayer(bguid))
                return;
            Playerbot::AnimaHooks::TradeOfferSnapshot snap;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(g_trade_snap_mtx);
                auto it = g_last_trade_snap.find(bguid);
                if (it != g_last_trade_snap.end())
                {
                    snap = std::move(it->second);
                    g_last_trade_snap.erase(it);
                    found = true;
                }
            }
            if (!found || snap.partner_guid != pguid)
                return;
            bool const got_any = !snap.items_received.empty() || snap.copper_received > 0;
            bool const gave_any = !snap.items_given.empty() || snap.copper_given > 0;
            if (!got_any && !gave_any)
                return;

            auto join_items = [](std::vector<std::string> const& list) -> std::string {
                std::string out;
                std::size_t const max_show = std::min<std::size_t>(4, list.size());
                for (std::size_t i = 0; i < max_show; ++i)
                {
                    if (i > 0)
                        out += ", ";
                    out += list[i];
                }
                return out;
            };

            std::string const items_joined = join_items(snap.items_received);
            std::string const given_joined = join_items(snap.items_given);
            char const* direction = (got_any && gave_any) ? "exchange" : (got_any ? "received" : "given");

            auto ev = MakePlayerNotice("trade.item_received", bot);
            ev.data_str.emplace_back("partner_name", partner->GetName());
            ev.data_str.emplace_back("items_received", items_joined);
            ev.data_str.emplace_back("items_given", given_joined);
            ev.data_str.emplace_back("direction", direction);
            ev.data_int.emplace_back("partner_guid", int64(pguid));
            ev.data_int.emplace_back("partner_is_bot", Playerbot::AnimaHooks::IsBotPlayer(pguid) ? 1 : 0);
            ev.data_int.emplace_back("items_received_count", int64(snap.items_received.size()));
            ev.data_int.emplace_back("items_given_count", int64(snap.items_given.size()));
            ev.data_int.emplace_back("copper_received", int64(snap.copper_received));
            ev.data_int.emplace_back("copper_given", int64(snap.copper_given));
            ev.data_int.emplace_back("is_gift", (got_any && !gave_any) ? 1 : 0);
            ev.data_int.emplace_back("has_upgrade", snap.has_upgrade ? 1 : 0);
            ev.data_int.emplace_back("max_quality", int64(snap.max_quality_received));
            EnrichPartyMeta(ev, bot);
            HodesAnima::Runtime::EmitWorldEvent(ev);
        };
        emit_for_bot(player, trader);
        emit_for_bot(trader, player);
#else
        (void)player; (void)trader;
#endif
    }
};

class hodes_anima_unit : public UnitScript
{
public:
    hodes_anima_unit() : UnitScript("hodes_anima_unit") { }

    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (damage == 0 || !HodesAnima::Runtime::HasActiveHook("combat.leave"))
            return;
        if (victim && victim->IsPlayer())
        {
            uint64 const vguid = victim->GetGUID().GetCounter();
            if (Playerbot::AnimaHooks::IsBotPlayer(vguid))
            {
                std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
                if (g_combat_stats.size() > 4096)
                    g_combat_stats.clear();
                auto& st = g_combat_stats[vguid];
                if (st.started_ms == 0)
                {
                    st.started_ms = GameTime::GetGameTimeMS();
                    st.max_hp = std::max<uint32>(1u, victim->GetMaxHealth());
                }
                st.total_damage_taken += damage;
                uint64 const hp_after = victim->GetHealth() > damage ? (victim->GetHealth() - damage) : 0u;
                int32 const pct_after = int32((hp_after * 100u) / std::max<uint32>(1u, st.max_hp));
                if (pct_after < st.min_hp_pct)
                    st.min_hp_pct = pct_after;
                if (attacker)
                    AddAttackerUnique(st, attacker->GetGUID().GetCounter());
                st.was_in_danger = st.was_in_danger || st.min_hp_pct <= 30 || st.attacker_guids.size() >= 2;
            }
        }
        if (attacker && attacker->IsPlayer() && victim && !victim->IsPlayer())
        {
            uint64 const hguid = attacker->GetGUID().GetCounter();
            if (Playerbot::AnimaHooks::IsBotPlayer(hguid))
                return;
            Unit* mob_target = victim->GetVictim();
            if (!mob_target || !mob_target->IsPlayer())
                return;
            uint64 const bguid = mob_target->GetGUID().GetCounter();
            if (!Playerbot::AnimaHooks::IsBotPlayer(bguid))
                return;
            uint64 const mob_max_hp = victim->GetMaxHealth();
            int32 const bot_hp_pct = mob_target->GetMaxHealth() > 0
                ? int32((int64(mob_target->GetHealth()) * 100) / mob_target->GetMaxHealth()) : 100;
            std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
            auto it = g_combat_stats.find(bguid);
            if (it == g_combat_stats.end())
                return;
            auto& st = it->second;
            if (bot_hp_pct <= 30 || st.was_in_danger || st.attacker_guids.size() >= 2)
            {
                st.was_in_danger = true;
                st.human_assist_dmg[hguid] += damage;
                if (mob_max_hp > 0 && st.human_assist_dmg[hguid] * 5u >= mob_max_hp && st.saved_by_guid == 0)
                {
                    st.saved_by_guid = hguid;
                    st.saved_by_name = attacker->GetName();
                    st.saved_by_is_bot = false;
                    st.saved_reason = "assist";
                }
            }
        }
#else
        (void)attacker; (void)victim; (void)damage;
#endif
    }

    void OnHealOutcome(Unit* healer, Unit* target, uint32 /*spellId*/, uint32 /*raw*/, uint32 effective) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (effective == 0 || !HodesAnima::Runtime::HasActiveHook("combat.leave"))
            return;
        if (!healer || !target || healer == target || !healer->IsPlayer() || !target->IsPlayer() || !target->IsInCombat())
            return;
        uint64 const hguid = healer->GetGUID().GetCounter();
        uint64 const bguid = target->GetGUID().GetCounter();
        if (Playerbot::AnimaHooks::IsBotPlayer(hguid) || !Playerbot::AnimaHooks::IsBotPlayer(bguid))
            return;
        uint32 const max_hp = std::max<uint32>(1u, target->GetMaxHealth());
        if (uint64(effective) * 10u < max_hp)
            return;
        uint64 const pre_hp = target->GetHealth() > effective ? (target->GetHealth() - effective) : 0u;
        int32 const pre_pct = int32((pre_hp * 100u) / max_hp);
        std::lock_guard<std::mutex> lk(g_combat_stats_mtx);
        auto& st = g_combat_stats[bguid];
        if (st.started_ms == 0)
        {
            st.started_ms = GameTime::GetGameTimeMS();
            st.max_hp = max_hp;
        }
        if (pre_pct <= 30 || st.was_in_danger || st.attacker_guids.size() >= 2)
        {
            if (pre_pct < st.min_hp_pct)
                st.min_hp_pct = pre_pct;
            st.was_in_danger = true;
            st.saved_by_guid = hguid;
            st.saved_by_name = healer->GetName();
            st.saved_by_is_bot = false;
            st.saved_reason = "heal";
        }
#else
        (void)healer; (void)target; (void)effective;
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
    void OnAddMember(Group* group, ObjectGuid guid) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        RefreshGroupHumanFlag(group);
#endif
        EmitForLeader("group.member_joined", group, guid);
    }
    void OnRemoveMember(Group* group, ObjectGuid guid, RemoveMethod /*method*/, ObjectGuid /*kicker*/, char const* /*reason*/) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        RefreshGroupHumanFlag(group);
#endif
        EmitForLeader("group.member_left", group, guid);
    }
    void OnChangeLeader(Group* group, ObjectGuid newLeaderGuid, ObjectGuid /*oldLeaderGuid*/) override
    {
        EmitForLeader("group.leader_changed", group, newLeaderGuid);
    }
    void OnDisband(Group* group) override
    {
#ifdef HODES_ANIMA_WITH_PLAYERBOT_V2
        if (group)
            HodesAnima::Runtime::RemoveGroupHumanFlag(group->GetGUID().GetCounter());
#endif
        EmitForLeader("group.disbanded", group);
    }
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
    new hodes_anima_unit();
    new hodes_anima_group();
    new hodes_anima_commandscript();
}
