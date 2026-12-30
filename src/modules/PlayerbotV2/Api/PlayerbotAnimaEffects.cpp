// PlayerbotAnimaEffects.cpp

#include "Api/PlayerbotAnimaEffects.h"

#include "Bot/BotAI.h"
#include "Bot/BotIntentEmitter.h"
#include "Bot/BotSnapshotView.h"
#include "ObjectGuid.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

namespace Playerbot::AnimaHooks {

void FillTickQueryBasicState(BotSnapshotView const& s, BotAI const& ai, TickQuery& q)
{
    q.bot_guid = s.guid().GetCounter();
    q.bot_name = s.name();
    q.level = s.level();
    q.hp_pct = s.hp_pct();
    q.mana_pct = s.power_pct(POWER_MANA);
    q.in_combat = s.in_combat();
    q.is_moving = s.is_moving();
    q.is_mounted = s.is_mounted();
    q.is_casting = s.is_casting();
    q.current_cast_spell_id = s.current_cast_spell_id();
    q.is_swimming = s.is_swimming();
    q.is_underwater = s.is_underwater();
    q.is_rooted = s.is_rooted();
    q.stand_state = 0;
    q.in_instance = s.is_in_instance();
    q.in_group = s.in_group();
    q.last_rule = ai.last_rule_fired() ? ai.last_rule_fired() : "";
    q.map_id = s.map_id();
    s.position(q.pos_x, q.pos_y, q.pos_z);

    uint32 const caps = RequiredCapabilities(q.hook_name.c_str());
    if ((caps & Cap_Buffs) != 0)
    {
        q.buffs.clear();
        for (auto const& a : s.raw().auras.own_auras)
        {
            BuffSummary b;
            b.spell_id = a.spell_id;
            b.caster_guid = a.caster.GetCounter();
            b.is_positive = !a.is_harmful;
            b.dispel_type = static_cast<uint8>(a.dispel_type);
            b.duration_ms = static_cast<int32>(a.remaining.count());
            b.stacks = a.stacks;
            if (SpellInfo const* si = sSpellMgr->GetSpellInfo(a.spell_id, DIFFICULTY_NONE))
            {
                if (si->SpellName && si->SpellName->Str[LOCALE_enUS])
                    b.spell_name = si->SpellName->Str[LOCALE_enUS];
                b.dispel_type = static_cast<uint8>(si->Dispel);
            }
            q.buffs.push_back(std::move(b));
        }
    }
}

void ApplyAnimaEffects(BotSnapshotView const& s,
                       BotAI& ai,
                       BotIntentEmitter& emit,
                       std::vector<ActionEffectData> const& effects)
{
    (void)ai;
    for (auto const& eff : effects)
    {
        if (eff.kind == "queue_moment")
        {
            bool moments_on = false;
            bool const queued = QueueMomentBridge(s.guid().GetCounter(), eff.str1, eff.str2, eff.str3, moments_on);
            if (!queued && !moments_on && eff.flag1 && !eff.str3.empty())
                emit.say(eff.str3);
        }
        else if (eff.kind == "emote" && !eff.str1.empty())
        {
            emit.emote_text(eff.str1);
        }
        else if (eff.kind == "chat" && !eff.str2.empty())
        {
            emit.say(eff.str2);
        }
        else if (eff.kind == "use_item" && eff.uint2 != 0)
        {
            ObjectGuid target = eff.uint1 != 0 ? ObjectGuid::Create<HighGuid::Player>(eff.uint1) : s.guid();
            emit.use_item_by_entry(eff.uint2, target);
        }
        else if (eff.kind == "cast_spell" && eff.uint2 != 0)
        {
            ObjectGuid target = s.guid();
            if (eff.str2 == "victim")
                target = s.victim();
            else if (eff.uint1 != 0)
                target = ObjectGuid::Create<HighGuid::Player>(eff.uint1);
            emit.cast(eff.uint2, target);
        }
        else if (eff.kind == "stop_movement")
        {
            emit.stop_movement(eff.flag1);
        }
        else if (eff.kind == "stand")
        {
            emit.stand();
        }
        else if (eff.kind == "mount")
        {
            emit.mount_appropriate();
        }
        else if (eff.kind == "dismount")
        {
            emit.dismount();
        }
        else if (eff.kind == "follow")
        {
            ObjectGuid target = eff.uint1 != 0 ? ObjectGuid::Create<HighGuid::Player>(eff.uint1) : s.controller_guid();
            if (!target.IsEmpty())
                emit.follow(target, eff.num1 > 0.0f ? eff.num1 : 5.0f, eff.num2);
        }
        else if (eff.kind == "move_to")
        {
            emit.move_to(eff.num1, eff.num2, eff.num3, eff.flag1);
        }
        else if (eff.kind == "start_attack" && eff.uint1 != 0)
        {
            emit.start_attack(ObjectGuid::Create<HighGuid::Creature>(0, 0, 0, eff.uint1));
        }
        else if (eff.kind == "stop_attack")
        {
            emit.stop_attack();
        }
        else if (eff.kind == "hold_position")
        {
            emit.stop_movement(true);
        }
        else if (eff.kind == "cancel_aura" && eff.uint2 != 0)
        {
            emit.cancel_aura(eff.uint2);
        }
    }
}

} // namespace Playerbot::AnimaHooks
