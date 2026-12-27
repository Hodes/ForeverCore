#include "ApRotation.h"
#include "../Api/PlayerbotAnimaHooks.h"
#include "../Bot/BotIntentEmitter.h"   // emitted_count() for emission feedback
#include "../Bot/BotSnapshotView.h"    // victim() for the raid school hold
#include <cmath>
#include <cstring>

namespace Playerbot {

namespace {
constexpr uint32 kPriestSmiteSpellId = 585;

float DistanceToVictim(BotSnapshotView const& bot)
{
    NearbyUnit const* v = bot.victim_info();
    if (!v)
        return 0.0f;
    float bx = 0.f, by = 0.f, bz = 0.f;
    bot.position(bx, by, bz);
    float const dx = v->x - bx, dy = v->y - by, dz = v->z - bz;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
} // namespace

bool ApRotation::tick(ApPredicateContext const& ctx, BotIntentEmitter& emit) const
{
    return tick(ctx, emit, nullptr);
}

bool ApRotation::tick(ApPredicateContext const& ctx, BotIntentEmitter& emit,
                      char const** out_rule_name) const
{
    // Raid damage-school rule (PveOrder::SchoolHint): keep the victim's
    // white damage (swing / Auto Shot / wand) in step with its avoided
    // schools before any rule runs. The spell side is gated in the emitter.
    emit.sync_school_hold(ctx.bot.victim());

    bool const anima_pilot_ok = AnimaHooks::HasCombatRuleHook()
        && !ctx.bot.is_in_instance()
        && !ctx.pvp.in_battleground
        && !ctx.pvp.in_arena;

    for (auto const& rule : rules_)
    {
        if (anima_pilot_ok && rule.name &&
            (std::strcmp(rule.name, "classic_mage:fire_blast") == 0 ||
             std::strcmp(rule.name, "classic_shadow:auto_attack") == 0))
        {
            AnimaHooks::CombatRuleQuery q;
            q.bot_guid = ctx.bot.guid().GetCounter();
            q.bot_name = ctx.bot.name();
            q.bot_class = (ctx.bot.cls() == 5) ? "priest" : ((ctx.bot.cls() == 8) ? "mage" : "");
            q.spec = ctx.bot.spec();
            q.level = ctx.bot.level();
            q.hp_pct = ctx.bot.hp_pct();
            q.mana_pct = ctx.bot.max_power(0) > 0 ? ctx.bot.power_pct(0) : 100;
            q.in_combat = ctx.bot.in_combat();
            q.is_moving = ctx.bot.is_moving();
            q.in_instance = false;
            q.in_pvp = false;
            q.has_wand = ctx.bot.raw().consumables.wand_school_mask != 0;
            q.rule_name = rule.name;
            q.victim_guid = ctx.bot.victim().GetCounter();
            q.victim_distance_yd = DistanceToVictim(ctx.bot);

            auto const verdict = AnimaHooks::QueryCombatRule(q);
            if (verdict.kind == AnimaHooks::DecisionKind::Skip)
                continue;
            if (verdict.kind == AnimaHooks::DecisionKind::Intent)
            {
                if (verdict.intent_name == "cast_spell" && verdict.spell_name == "smite")
                {
                    const uint32 before = emit.emitted_count();
                    emit.cast(kPriestSmiteSpellId, ctx.bot.victim());
                    if (emit.emitted_count() > before)
                    {
                        if (out_rule_name) *out_rule_name = "anima:priest_smite";
                        return true;
                    }
                }
                else if (verdict.intent_name == "approach_target")
                {
                    if (NearbyUnit const* v = ctx.bot.victim_info())
                    {
                        const uint32 before = emit.emitted_count();
                        emit.move_to(v->x, v->y, v->z, /*run*/ true);
                        if (emit.emitted_count() > before)
                        {
                            if (out_rule_name) *out_rule_name = "anima:priest_approach";
                            return true;
                        }
                    }
                }
            }
        }

        if (rule.predicate(ctx))
        {
            const uint32 before = emit.emitted_count();
            rule.action(ctx, emit);
            if (emit.emitted_count() == before)
                continue;
            if (out_rule_name) *out_rule_name = rule.name;
            return true;
        }
    }
    if (out_rule_name) *out_rule_name = nullptr;
    return false;
}

bool AlwaysTrue(ApPredicateContext const&) { return true; }

} // namespace Playerbot
