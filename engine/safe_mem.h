#pragma once
// Fault-tolerant reads of game memory. Objects can be freed while the cheat thread reads them
// (level loads, garbage collection), and a stale object yields garbage pointers. A plain read
// of such memory crashes the game; GuardedCopy returns false instead.
#include <cstddef>
#include <cstdint>

namespace pbz {

// Registers the vectored exception handler GuardedCopy relies on. Call once, early.
void InstallGuardedCopyHandler();

// Copies `size` bytes from `src` to `dst`. Returns false if any byte of `src` is unreadable.
// Only `src` is protected; `dst` must be valid memory.
bool GuardedCopy(void* dst, const void* src, size_t size);

// True if `ip` lies inside GuardedCopy's copy loop (faults there are expected and handled).
bool IsGuardedCopyAddress(uintptr_t ip);

// Reads a reserved (unreadable) page once. True if the fault was caught and reported as a
// failed read, i.e. no other exception handler in the process got in the way.
bool GuardedCopySelfTest();

}  // namespace pbz
