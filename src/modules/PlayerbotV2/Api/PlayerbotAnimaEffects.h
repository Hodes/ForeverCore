// PlayerbotAnimaEffects.h
//
// Shared helper for populating generic TickQuery state (including on-demand
// buffs/debuffs) and applying generic ActionEffectData intents to
// BotIntentEmitter. Keeps State_Idle / State_InGroup / State_InCombat diffs minimal.

#pragma once

#include "Api/PlayerbotAnimaHooks.h"

#include <vector>

namespace Playerbot {
class BotAI;
class BotIntentEmitter;
class BotSnapshotView;
}

namespace Playerbot::AnimaHooks {

void FillTickQueryBasicState(BotSnapshotView const& s, BotAI const& ai, TickQuery& q);

void ApplyAnimaEffects(BotSnapshotView const& s,
                       BotAI& ai,
                       BotIntentEmitter& emit,
                       std::vector<ActionEffectData> const& effects);

} // namespace Playerbot::AnimaHooks
