#pragma once
// The game's map-loading state machine (MoveMapStep) and network check, logged with the stalled-loading dumps:
// which step a stuck loading screen sits in (game_steps.cpp).
namespace dsr::hle::game {
void LogLoadingSteps();
}
