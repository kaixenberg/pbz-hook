#pragma once
// Code hooks for plugins: byte-pattern search in the game's code (cached per game build),
// mid-function hooks with full register access, and byte patches. Everything is owned by the
// plugin that created it and is undone when that plugin unloads.
#include <cstddef>
#include <cstdint>

#include "pbz_sdk.h"

namespace pbz::hooks {

bool Initialize();  // MinHook

uintptr_t FindPattern(const char* pattern);  // 0 if not found
int InstructionLength(uintptr_t address);    // 0 if not decodable

PBZHook* CreateMidHook(void* owner, uintptr_t address, PBZMidHookFn fn, void* user);
bool EnableMidHook(PBZHook* hook, bool enable);
int HookedLength(PBZHook* hook);

PBZPatch* CreatePatch(void* owner, uintptr_t address, const void* bytes, size_t size);
bool EnablePatch(PBZPatch* patch, bool enable);

// Disables every hook and patch of `owner` and waits until no thread is still running one of
// its hook handlers, so the owner's code can be unloaded.
void ReleaseOwner(void* owner);

}  // namespace pbz::hooks
