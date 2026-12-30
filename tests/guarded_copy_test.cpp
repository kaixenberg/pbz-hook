// Standalone test for GuardedCopy (src/safe_mem.cpp). Built by tests/build_tests.sh.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "safe_mem.h"

static int g_failures = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);        \
            ++g_failures;                                              \
        }                                                              \
    } while (0)

int main() {
    pbz::InstallGuardedCopyHandler();
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const size_t page = si.dwPageSize;

    // 1. Valid copies: every size 0..64 from every misalignment 0..7.
    unsigned char src[128], dst[128];
    for (int i = 0; i < 128; ++i) src[i] = static_cast<unsigned char>(i * 7 + 3);
    bool allOk = true;
    for (size_t off = 0; off < 8; ++off)
        for (size_t n = 0; n <= 64; ++n) {
            std::memset(dst, 0xCC, sizeof(dst));
            allOk &= pbz::GuardedCopy(dst, src + off, n) && std::memcmp(dst, src + off, n) == 0 && dst[n] == 0xCC;
        }
    CHECK(allOk);

    // 2. Reserved, uncommitted memory.
    auto* reserved = static_cast<unsigned char*>(VirtualAlloc(nullptr, page * 4, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(!pbz::GuardedCopy(dst, reserved, 8));

    // 3. Read that starts readable and runs into an uncommitted page.
    VirtualAlloc(reserved, page, MEM_COMMIT, PAGE_READWRITE);
    CHECK(pbz::GuardedCopy(dst, reserved + page - 8, 8));
    CHECK(!pbz::GuardedCopy(dst, reserved + page - 4, 16));
    CHECK(!pbz::GuardedCopy(dst, reserved + page - 3, 5));

    // 4. PAGE_NOACCESS.
    auto* noAccess = static_cast<unsigned char*>(VirtualAlloc(nullptr, page, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS));
    CHECK(!pbz::GuardedCopy(dst, noAccess, 4));

    // 5. Guard page: the read fails and the guard bit is still set afterwards.
    auto* guard = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, page, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD));
    CHECK(!pbz::GuardedCopy(dst, guard, 8));
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(guard, &mbi, sizeof(mbi));
    CHECK((mbi.Protect & PAGE_GUARD) != 0);
    CHECK(!pbz::GuardedCopy(dst, guard, 8));  // still guarded: fails again

    // 6. Null and kernel addresses.
    CHECK(!pbz::GuardedCopy(dst, nullptr, 8));
    CHECK(!pbz::GuardedCopy(dst, reinterpret_cast<void*>(0x84), 8));
    CHECK(!pbz::GuardedCopy(dst, reinterpret_cast<void*>(0xFFFF800000000000ull), 8));

    // 7. Speed of successful reads.
    auto t0 = std::chrono::steady_clock::now();
    uint64_t sink = 0, value = 0;
    for (int i = 0; i < 10'000'000; ++i) {
        pbz::GuardedCopy(&value, src + (i & 7), 8);
        sink += value;
    }
    double okNs = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 1e7;

    // 8. Speed of faulting reads.
    t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20'000; ++i) pbz::GuardedCopy(&value, reserved + page * 2, 8);
    double faultUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 2e4;

    // 9. Several threads mixing good and faulting reads.
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 50'000; ++i) {
                uint64_t v = 0;
                bool bad = (i + t) % 3 == 0;
                bool ok = pbz::GuardedCopy(&v, bad ? static_cast<void*>(reserved + page * 3) : src, 8);
                if (ok == bad) ++wrong;
            }
        });
    for (auto& th : threads) th.join();
    CHECK(wrong == 0);

    std::printf("successful read: %.1f ns, faulting read: %.2f us (sink %llu)\n", okNs, faultUs,
                static_cast<unsigned long long>(sink & 1));
    std::printf(g_failures ? "%d FAILURE(S)\n" : "ALL PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
