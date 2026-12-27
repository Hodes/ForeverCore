#pragma once

#include "Define.h"
#include <G3D/Vector3.h>
#include <vector>

class Player;

namespace HodesAnima::Movement {

void ReloadConfig();
bool IsEnabled();
float RoadLateralMaxYards();
bool IsJumpPersonalityEnabled();
bool IsFaceOnChatEnabled();
bool IsChatPaused(Player* p);
bool ApplyRouteVariation(Player* p, std::vector<G3D::Vector3>& pts, bool run);
float ModifyJumpRate(Player* p, float baseRate);
void OnPlayerSpoke(Player* speaker, uint32 chatType, Player* whisperReceiver);

} // namespace HodesAnima::Movement
