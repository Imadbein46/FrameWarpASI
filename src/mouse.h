// Where the mouse points, as fresh as it can be had. Two adapters behind one interface:
//  - raw input takeover: the game's raw mouse input arrives here first and is passed on (games using GetRawInputData);
//  - low-level mouse hook: watches only, never touches the game's input (everything else).
#pragma once
#include <windows.h>
#include "core.h"

namespace mouse {
void start(HWND gameWindow, bool takeover);  // cheap to call every frame; MinHook must be initialised
core::MouseHistory::Sample latest();
core::MouseHistory::Sample at(uint64_t us);
const char* source();
}
uint64_t nowUs();
void logLine(const char* fmt, ...);
