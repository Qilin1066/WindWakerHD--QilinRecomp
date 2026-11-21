// ProcUI (proc_ui): how a program learns it is in the foreground, and that
// it is to close.
//
// On the console the HOME Menu and the other system screens take the
// foreground from a program and give it back; here nothing does, so a
// program is always in the foreground, until the player closes the window.
// Then the next ProcUIProcessMessages tells it it is exiting (after running
// its exit callbacks), so it can finish what it is writing and return, which
// it is given a few seconds to do (main.cpp).
//
// The order of what the console does when a program is closed (whether a
// release of the foreground, with the save callback and the release
// callbacks, comes before the exit) is not checked yet: the exit callbacks
// and EXITING alone are given until a run on the console's own behaviour
// says otherwise.
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "cafe.hpp"
#include "procui.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;

namespace {

// ProcUIStatus
constexpr uint32_t kInForeground = 0, kExiting = 3;
// ProcUICallbackType
// (0 acquire, 1 release, 2 exit, 3 and 4 network I/O start and stop, 5 HOME button denied)
constexpr uint32_t kCallbackExit = 2, kCallbackTypes = 6;

std::atomic<bool> g_exit_requested{false};
std::atomic<bool> g_exiting{false};  // told the program, so it is closing
std::mutex g_mutex;
bool g_initialised = false;
uint32_t g_save_callback = 0, g_save_param = 0;
struct Callback {
    uint32_t fn, param, priority;
};
std::vector<Callback> g_callbacks[kCallbackTypes];

void call_all(rt::Cpu& c, uint32_t type) {
    std::vector<Callback> list;
    {
        const std::lock_guard g(g_mutex);
        list = g_callbacks[type];
    }
    // Higher priorities first, as registered within one.
    std::stable_sort(list.begin(), list.end(), [](const Callback& a, const Callback& b) { return a.priority > b.priority; });
    for (const Callback& cb : list) {
        c.r[3] = cb.param;
        rt::call(c, cb.fn);
    }
}

// void ProcUIInit(ProcUISaveCallback), ProcUIInitEx(ProcUISaveCallbackEx, void* param)
void ProcUIInit(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_initialised = true;
    g_save_callback = c.r[3];
    g_save_param = 0;
}
void ProcUIInitEx(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_initialised = true;
    g_save_callback = c.r[3];
    g_save_param = c.r[4];
}
void ProcUISetSaveCallback(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    g_save_callback = c.r[3];
    g_save_param = c.r[4];
}
void ProcUIShutdown(rt::Cpu&) {
    const std::lock_guard g(g_mutex);
    g_initialised = false;
    for (auto& list : g_callbacks) list.clear();
}

// ProcUIStatus ProcUIProcessMessages(BOOL block)
void ProcUIProcessMessages(rt::Cpu& c) {
    {
        const std::lock_guard g(g_mutex);
        if (!g_initialised) rt::fatal(&c, "ProcUIProcessMessages before ProcUIInit");
    }
    if (g_exit_requested.load() && !g_exiting.exchange(true)) {
        rt::log("ProcUI: telling the program to exit");
        call_all(c, kCallbackExit);
    }
    c.r[3] = g_exiting.load() ? kExiting : kInForeground;
}
// ProcUIStatus ProcUISubProcessMessages(BOOL block): the same, for a
// program's other threads; it doesn't run the callbacks.
void ProcUISubProcessMessages(rt::Cpu& c) { c.r[3] = g_exiting.load() ? kExiting : kInForeground; }

void ProcUIInForeground(rt::Cpu& c) { c.r[3] = g_exiting.load() ? 0 : 1; }
void ProcUIIsRunning(rt::Cpu& c) {
    const std::lock_guard g(g_mutex);
    c.r[3] = g_initialised ? 1 : 0;
}

// void ProcUIRegisterCallback(ProcUICallbackType, ProcUICallback, void* param, uint32_t priority)
void ProcUIRegisterCallback(rt::Cpu& c) {
    const uint32_t type = c.r[3];
    if (type >= kCallbackTypes) rt::fatal(&c, "ProcUIRegisterCallback with callback type %u, which isn't one", type);
    const std::lock_guard g(g_mutex);
    g_callbacks[type].push_back({c.r[4], c.r[5], c.r[6]});
}
void ProcUIClearCallbacks(rt::Cpu&) {
    const std::lock_guard g(g_mutex);
    for (auto& list : g_callbacks) list.clear();
}

// void ProcUIDrawDoneRelease(void): only meaningful while the foreground is
// being released, which never happens here.
void ProcUIDrawDoneRelease(rt::Cpu&) {}
// void ProcUISetMEM1Storage(void* buffer, uint32_t size): where the system
// would keep MEM1's contents while the program is in the background. MEM1 is
// never taken from it here.
void ProcUISetMEM1Storage(rt::Cpu&) {}
// void ProcUISetBucketStorage(void*, uint32_t): the same, for the foreground bucket.
void ProcUISetBucketStorage(rt::Cpu&) {}

// The save callback's answer: "ready to be released" (coreinit's).
void OSSavesDone_ReadyToRelease(rt::Cpu&) {}

const rt::NativeEntry kProcUI[] = {
    {"proc_ui", "ProcUIInit", ProcUIInit},
    {"proc_ui", "ProcUIInitEx", ProcUIInitEx},
    {"proc_ui", "ProcUISetSaveCallback", ProcUISetSaveCallback},
    {"proc_ui", "ProcUIShutdown", ProcUIShutdown},
    {"proc_ui", "ProcUIProcessMessages", ProcUIProcessMessages},
    {"proc_ui", "ProcUISubProcessMessages", ProcUISubProcessMessages},
    {"proc_ui", "ProcUIInForeground", ProcUIInForeground},
    {"proc_ui", "ProcUIIsRunning", ProcUIIsRunning},
    {"proc_ui", "ProcUIRegisterCallback", ProcUIRegisterCallback},
    {"proc_ui", "ProcUIClearCallbacks", ProcUIClearCallbacks},
    {"proc_ui", "ProcUIDrawDoneRelease", ProcUIDrawDoneRelease},
    {"proc_ui", "ProcUISetMEM1Storage", ProcUISetMEM1Storage},
    {"proc_ui", "ProcUISetBucketStorage", ProcUISetBucketStorage},
    {"coreinit", "OSSavesDone_ReadyToRelease", OSSavesDone_ReadyToRelease},
};

}  // namespace

void request_exit() { g_exit_requested.store(true); }
bool exit_requested() { return g_exit_requested.load(); }
bool program_told_to_exit() { return g_exiting.load(); }

void provide_procui() { rt::provide(kProcUI); }

}  // namespace windwaker
