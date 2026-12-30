#pragma once
// Work queued for the game thread. The game pumps its window messages once per frame on the
// game thread, outside the world tick; a private window message makes the hooked window
// procedure run the queued tasks there, where calling game functions is safe.
#include <windows.h>

#include "pbz_sdk.h"

namespace pbz::gamethread {

void SetWindow(HWND hwnd);  // the game window (its thread is the game thread)
HWND Window();
UINT Message();             // the private message id
bool Post(void* owner, PBZCallback fn, void* user);
void RunPending();          // called by the window procedure for Message()
bool IsGameThread();
void ReleaseOwner(void* owner);  // drops the owner's queued tasks; waits for one that is running

}  // namespace pbz::gamethread
