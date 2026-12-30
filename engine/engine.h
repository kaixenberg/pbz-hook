#pragma once
#include <string>

namespace pbz::engine {

// Starts the engine thread: Unreal reflection, plugins, ticks, hot reload, commands.
void Start();

// SDK dump (classes, structs, enums, functions with offsets) into PBZHook\dump\.
void RequestDump();
std::string DumpStatus();

// The menu opens only while a save is loaded (in game or paused); notifications show anytime.
// If the game's state can't be read for a minute, the menu is allowed so it can show why.
bool MenuAllowed();
const char* MenuBlockedReason();  // toast text when it isn't

}  // namespace pbz::engine
