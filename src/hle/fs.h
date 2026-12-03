#pragma once
#include <string>

namespace dsr::hle::fs {
// Translates a guest path ("system:/movww/frpg_title.mp4") into a host path using the current mounts.
bool ResolveGuestPath(const char* guest, std::string* host);
// The last file opens and save commits (path, mode, result, when, which thread), logged at Info level: what the game
// loaded last before a loading screen stopped moving (light-frame dumps).
void LogRecentFileActivity();
}  // namespace dsr::hle::fs
