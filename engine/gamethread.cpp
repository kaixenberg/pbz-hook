#include "gamethread.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace pbz::gamethread {
namespace {

struct Task {
    void* owner;
    PBZCallback fn;
    void* user;
};

std::atomic<HWND> g_hwnd{nullptr};
std::atomic<DWORD> g_threadId{0};
UINT g_message = 0;
std::mutex g_mutex;
std::condition_variable g_idle;
std::deque<Task> g_queue;
void* g_running = nullptr;  // owner of the task being run
thread_local bool t_inRun = false;

}  // namespace

void SetWindow(HWND hwnd) {
    if (!g_message) g_message = RegisterWindowMessageW(L"PBZHook.RunGameThreadTasks");
    g_threadId = GetWindowThreadProcessId(hwnd, nullptr);
    g_hwnd = hwnd;
}

HWND Window() { return g_hwnd.load(); }

UINT Message() { return g_message; }

bool IsGameThread() { return g_threadId.load() != 0 && GetCurrentThreadId() == g_threadId.load(); }

bool Post(void* owner, PBZCallback fn, void* user) {
    HWND hwnd = g_hwnd.load();
    if (!hwnd || !fn) return false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_queue.push_back({owner, fn, user});
    }
    return PostMessageW(hwnd, g_message, 0, 0) != 0;
}

void RunPending() {
    if (t_inRun) return;  // a task pumped messages itself: finish the outer run first
    t_inRun = true;
    for (int n = 0; n < 64; ++n) {
        Task task;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_queue.empty()) break;
            task = g_queue.front();
            g_queue.pop_front();
            g_running = task.owner;
        }
        task.fn(task.user);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_running = nullptr;
        }
        g_idle.notify_all();
    }
    t_inRun = false;
    bool more = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        more = !g_queue.empty();
    }
    if (more) PostMessageW(g_hwnd.load(), g_message, 0, 0);
}

void ReleaseOwner(void* owner) {
    std::unique_lock<std::mutex> lock(g_mutex);
    for (auto it = g_queue.begin(); it != g_queue.end();) it = it->owner == owner ? g_queue.erase(it) : it + 1;
    g_idle.wait_for(lock, std::chrono::seconds(5), [&] { return g_running != owner; });
}

}  // namespace pbz::gamethread
