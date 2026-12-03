// The scheduler and coreinit's thread functions (kernel.hpp says how they work).
#include <cstdlib>
#include <map>
#include <cstdarg>
#include <cstdio>
#include "kernel.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <csignal>
#include <cstring>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "cafe.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/profile.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker::kernel {

using namespace qilin;

enum class State : uint8_t { Created, Ready, Running, Waiting, Sleeping, Exited, Dead };

// Cafe OS's own numbers for OSThread::state.
uint8_t guest_state(State s) {
    switch (s) {
    case State::Created: return 0;
    case State::Ready: return 1;
    case State::Running: return 2;
    case State::Waiting:
    case State::Sleeping: return 4;
    case State::Exited:
    case State::Dead: return 8;
    }
    return 0;
}

const char* state_name(State s) {
    switch (s) {
    case State::Created: return "created";
    case State::Ready: return "ready";
    case State::Running: return "running";
    case State::Waiting: return "waiting";
    case State::Sleeping: return "sleeping";
    case State::Exited: return "exited";
    case State::Dead: return "dead";
    }
    return "?";
}

struct Thread {
    uint32_t guest = 0;
    uint32_t id = 0;
    std::string label;  // a system thread's name
    uint32_t entry = 0, argc = 0, argv = 0, stack_top = 0, stack_bottom = 0;
    int priority = 16;
    uint32_t affinity = kAffinityAny;
    bool detached = false;
    bool system = false;
    void (*body)(rt::Cpu&, void*) = nullptr;
    void* body_arg = nullptr;

    State state = State::Created;
    int core = -1, last_core = kMainCore;
    int suspend = 1;
    uint32_t exit_value = 0;
    bool granted = false, woken = false;
    uint64_t seq = 0;
    WaitQueue* queue = nullptr;
    const char* what = "";
    uint32_t object = 0;
    WaitQueue joiners, resumers;
    uint32_t specific[16] = {};
    uint32_t name = 0, cleanup = 0, deallocator = 0;
    bool interrupts = true;
    bool cancel_disabled = false;
    std::condition_variable cv;
    rt::Cpu* cpu = nullptr;  // while the thread runs, for QILIN_PROFILE's sampler (under g_lock)
#if defined(_WIN32)
    HANDLE host = nullptr;  // for the sampler: its host thread (never closed: a thread outlives its OSThread)
#else
    pthread_t host{};
    bool has_host = false;
    std::atomic<uintptr_t> sampled_pc{0};  // the sampler's signal handler writes the thread's pc here
#endif
};

namespace {

std::mutex g_lock;
Thread* g_owner[kCores] = {};
std::vector<Thread*> g_ready;
std::atomic<size_t> g_ready_count{0};
// For each core, the best (lowest) priority of the ready threads that may run
// on it (INT_MAX: none), kept by dispatch(): a running thread checks it at
// every Cafe OS call without the lock, which a thread calling millions of
// times a second otherwise held the others up on.
std::atomic<int> g_ready_best[kCores];
std::vector<std::unique_ptr<Thread>> g_all;       // never freed: a thread outlives its OSThread
std::unordered_map<uint32_t, Thread*> g_by_guest;  // the latest thread created at each OSThread
uint64_t g_seq = 0;
uint32_t g_next_id = 1;
int g_timed = 0, g_sleepers = 0, g_external = 0, g_parked = 0;
std::atomic<bool> g_pause{false};
std::condition_variable g_resume;
uint32_t g_sda2 = 0, g_sda = 0;
thread_local Thread* tl_thread = nullptr;

constexpr uint32_t kSystemBase = 0x01000000u;
uint32_t g_system_next = kSystemBase;
std::mutex g_system_mutex;

void put_field32(const Thread* t, uint32_t field, uint32_t v) {
    if (t->guest) rt::poke32(t->guest + field, v);
}
void put_state(const Thread* t) {
    if (t->guest) rt::poke8(t->guest + thread_field::state, guest_state(t->state));
}

bool may_run_on(const Thread* t, int core) { return (t->affinity >> core) & 1; }

// Gives every free core to the best ready thread that may use it.
void dispatch() {
    for (int core = 0; core < kCores; ++core) {
        if (g_owner[core]) continue;
        auto best = g_ready.end();
        for (auto it = g_ready.begin(); it != g_ready.end(); ++it) {
            Thread* r = *it;
            if (!may_run_on(r, core)) continue;
            if (best == g_ready.end() || r->priority < (*best)->priority ||
                (r->priority == (*best)->priority && r->seq < (*best)->seq))
                best = it;
        }
        if (best == g_ready.end()) continue;
        Thread* t = *best;
        g_ready.erase(best);
        g_owner[core] = t;
        t->core = core;
        t->granted = true;
        t->cv.notify_one();
    }
    g_ready_count.store(g_ready.size(), std::memory_order_relaxed);
    for (int core = 0; core < kCores; ++core) {
        int best = INT_MAX;
        for (const Thread* r : g_ready)
            if (may_run_on(r, core)) best = std::min(best, r->priority);
        g_ready_best[core].store(best, std::memory_order_relaxed);
    }
}

void make_ready(Thread* t) {
    t->state = State::Ready;
    t->seq = ++g_seq;
    put_state(t);
    g_ready.push_back(t);
    dispatch();
}

void release(Thread* t) {
    if (t->core < 0) rt::fatal(nullptr, "the scheduler released a core a thread doesn't hold");
    g_owner[t->core] = nullptr;
    t->last_core = t->core;
    t->core = -1;
    dispatch();
}

void wait_granted(std::unique_lock<std::mutex>& lk, Thread* t) {
    while (!t->granted) t->cv.wait(lk);
    t->granted = false;
    t->state = State::Running;
    put_state(t);
}

std::string describe_locked();

// Every thread waits, and nothing outside the guest will wake one: on the
// console the program would hang here. Say so, with what each waits for.
void check_hang() {
    for (const Thread* o : g_owner)
        if (o) return;
    if (!g_ready.empty() || g_timed || g_sleepers || g_external || g_parked) return;
    rt::fatal(nullptr, "every guest thread is waiting and nothing will wake one (the program would hang):\n%s",
              describe_locked().c_str());
}

std::string describe_locked() {
    std::string s;
    for (const auto& t : g_all) {
        if (t->state == State::Dead) continue;
        char line[256];
        std::string name = t->label;
        if (name.empty() && t->name && rt::mapped(t->name, 1)) {
            for (uint32_t a = t->name; name.size() < 48 && rt::mapped(a, 1) && rt::peek8(a); ++a)
                name += static_cast<char>(rt::peek8(a));
        }
        std::snprintf(line, sizeof line, "  thread %u %08X \"%s\": priority %d, affinity %u, %s", t->id, t->guest,
                      name.c_str(), t->priority, t->affinity, state_name(t->state));
        s += line;
        if (t->core >= 0) s += " on core " + std::to_string(t->core);
        if (t->state == State::Waiting) {
            std::snprintf(line, sizeof line, " for %s %08X", t->what, t->object);
            s += line;
        }
        s += '\n';
    }
    return s;
}

// Host threads with a stack of their own size: lifted code nests as deeply as
// the guest's own, so the host default (as little as 512 KiB) is not enough.
constexpr size_t kHostStack = 16u << 20;

void start_host_thread(void (*fn)(void*), void* arg) {
    struct Start {
        void (*fn)(void*);
        void* arg;
    };
    auto* start = new Start{fn, arg};
#if defined(_WIN32)
    HANDLE h = CreateThread(
        nullptr, kHostStack,
        [](LPVOID p) -> DWORD {
            std::unique_ptr<Start> s(static_cast<Start*>(p));
            rt::prepare_crash_stack();  // lifted calls nest deep: an overflow is reported too
            s->fn(s->arg);
            return 0;
        },
        start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) rt::fatal(nullptr, "cannot start a host thread");
    CloseHandle(h);
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kHostStack);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t id;
    const int err = pthread_create(
        &id, &attr,
        [](void* p) -> void* {
            std::unique_ptr<Start> s(static_cast<Start*>(p));
            rt::prepare_crash_stack();  // lifted calls nest deep: an overflow is reported too
            s->fn(s->arg);
            return nullptr;
        },
        start);
    pthread_attr_destroy(&attr);
    if (err) rt::fatal(nullptr, "cannot start a host thread (error %d)", err);
#endif
}

// Stacks for running a deallocator: it may free the thread's own stack, so it
// can't run on it. Reused, 16 KiB each.
std::vector<uint32_t> g_exit_stacks;
constexpr uint32_t kExitStack = 16 * 1024;

uint32_t take_exit_stack() {
    if (!g_exit_stacks.empty()) {
        const uint32_t s = g_exit_stacks.back();
        g_exit_stacks.pop_back();
        return s;
    }
    return system_alloc(kExitStack, 16);
}

// Calls guest code from the scheduler (a callback): fn(r3, r4) on `c`, with
// the stack pointer at `sp` when it's not 0.
void call_guest(rt::Cpu& c, uint32_t fn, uint32_t r3, uint32_t r4, uint32_t sp = 0) {
    const uint32_t saved_sp = c.r[1];
    if (sp) {
        c.r[1] = sp;
        rt::poke32(sp, 0);
    }
    c.r[3] = r3;
    c.r[4] = r4;
    c.lr = 0;
    try {
        rt::call(c, fn);
    } catch (const ThreadExit&) {
        // OSExitThread from inside a cleanup or deallocator: it ends there.
    }
    c.r[1] = saved_sp;
}

void note_host_thread(Thread* t);  // the profiler's (below)
void thread_main(void* arg) {
    Thread* t = static_cast<Thread*>(arg);
    rt::Cpu c = rt::new_cpu();
    init_context(c);
    rt::set_thread_cpu(&c);
    rt::fast_fp_thread();
    tl_thread = t;
    {
        auto lk = lock();
        t->cpu = &c;
        note_host_thread(t);
        wait_granted(lk, t);
    }
    struct Forget {  // the sampler mustn't see this Cpu once it's gone
        Thread* t;
        ~Forget() {
            const std::lock_guard g(g_lock);
            t->cpu = nullptr;
        }
    } forget{t};
    uint32_t result = 0;
    try {
        if (t->system) {
            c.r[1] = (t->stack_top & ~15u) - 16;
            rt::poke32(c.r[1], 0);
            t->body(c, t->body_arg);
        } else {
            c.r[1] = (t->stack_top & ~15u) - 16;
            rt::poke32(c.r[1], 0);
            rt::poke32(c.r[1] + 4, 0);
            c.r[2] = g_sda2;
            c.r[13] = g_sda;
            c.r[3] = t->argc;
            c.r[4] = t->argv;
            c.lr = 0;
            rt::call(c, t->entry);
            result = c.r[3];
        }
    } catch (const ThreadExit& e) {
        result = e.value;
    }
    // Ending: the cleanup callback on the thread's own stack; the thread is
    // terminated; the deallocator runs on a stack of the runtime's (it may
    // free the thread's); then whoever waits in OSJoinThread is woken, so a
    // join returns after the deallocator, whichever core each is on.
    if (t->cleanup) call_guest(c, t->cleanup, t->guest, t->stack_bottom);
    uint32_t exit_stack = 0;
    uint32_t deallocator = 0;
    {
        auto lk = lock();
        t->exit_value = result;
        t->state = t->detached ? State::Dead : State::Exited;
        put_field32(t, thread_field::exit_value, result);
        put_state(t);
        deallocator = t->deallocator;
        if (deallocator) exit_stack = take_exit_stack();
    }
    if (deallocator) call_guest(c, deallocator, t->guest, t->stack_bottom, exit_stack + kExitStack - 16);
    auto lk = lock();
    if (exit_stack) g_exit_stacks.push_back(exit_stack);
    wake_all(t->joiners);
    release(t);
    tl_thread = nullptr;
    rt::set_thread_cpu(nullptr);
}

Thread* new_thread() {
    g_all.push_back(std::make_unique<Thread>());
    Thread* t = g_all.back().get();
    t->id = g_next_id++;
    return t;
}

// ---------------------------------------------------------------- the API

Thread* thread_arg(rt::Cpu& c, uint32_t guest, const char* function) {
    Thread* t = find(guest);
    if (!t) rt::fatal(&c, "%s on %08X, which isn't a thread", function, guest);
    return t;
}

// BOOL OSCreateThread(OSThread*, entry, argc, argv, stack top, stack size, priority, attributes)
void create_thread(rt::Cpu& c, uint32_t guest, uint32_t entry, uint32_t argc, uint32_t argv, uint32_t stack,
                   uint32_t stack_size, int32_t priority, uint32_t attr) {
    auto lk = lock();
    if (priority < 0 || priority > 31) {
        c.r[3] = 0;
        return;
    }
    if (Thread* old = find(guest); old && old->state != State::Exited && old->state != State::Dead && old->state != State::Created)
        rt::fatal(&c, "OSCreateThread over thread %08X, which is still %s", guest, state_name(old->state));
    if (!rt::mapped(guest, kThreadSize)) rt::fatal(&c, "OSCreateThread: %08X isn't memory", guest);
    Thread* t = new_thread();
    t->guest = guest;
    t->entry = entry;
    t->argc = argc;
    t->argv = argv;
    t->stack_top = stack;
    t->stack_bottom = stack - stack_size;
    t->priority = priority;
    t->affinity = attr & kAffinityAny;
    if (t->affinity == 0) t->affinity = 1u << current()->core;  // none given: the creator's core
    t->detached = (attr & kDetached) != 0;
    g_by_guest[guest] = t;
    std::memset(rt::guest_ptr(guest), 0, kThreadSize);
    rt::poke32(guest + thread_field::context_tag, 0x4F53436F);  // "OSContxt"
    rt::poke32(guest + thread_field::context_tag + 4, 0x6E747874);
    rt::poke32(guest + thread_field::tag, kThreadTag);
    rt::poke8(guest + thread_field::attr, static_cast<uint8_t>(attr));
    rt::poke16(guest + thread_field::id, static_cast<uint16_t>(t->id));
    rt::poke32(guest + thread_field::suspend, 1);
    rt::poke32(guest + thread_field::priority, static_cast<uint32_t>(priority));
    rt::poke32(guest + thread_field::base_priority, static_cast<uint32_t>(priority));
    rt::poke32(guest + thread_field::stack_start, stack);
    rt::poke32(guest + thread_field::stack_end, t->stack_bottom);
    rt::poke32(guest + thread_field::entry, entry);
    put_state(t);
    c.r[3] = 1;
}

void OSCreateThread(rt::Cpu& c) {
    create_thread(c, c.r[3], c.r[4], c.r[5], c.r[6], c.r[7], c.r[8], static_cast<int32_t>(c.r[9]), c.r[10]);
}
// OSCreateThreadType: the same, and a thread type (on the stack) that changes nothing here.
void OSCreateThreadType(rt::Cpu& c) { OSCreateThread(c); }

// int32_t OSResumeThread(OSThread*): the suspend count before.
void OSResumeThread(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSResumeThread");
    const int before = t->suspend;
    if (t->suspend > 0 && --t->suspend == 0) {
        put_field32(t, thread_field::suspend, 0);
        if (t->state == State::Created) {
            make_ready(t);
            start_host_thread(thread_main, t);
        } else {
            wake_all(t->resumers);
        }
    } else {
        put_field32(t, thread_field::suspend, static_cast<uint32_t>(t->suspend));
    }
    c.r[3] = static_cast<uint32_t>(before);
}

// int32_t OSSuspendThread(OSThread*): the suspend count before.
void OSSuspendThread(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSSuspendThread");
    Thread* self = current();
    const int before = t->suspend;
    if (t == self) {
        ++t->suspend;
        put_field32(t, thread_field::suspend, static_cast<uint32_t>(t->suspend));
        while (t->suspend > 0) wait(lk, t->resumers, "OSResumeThread on itself", t->guest);
    } else if (t->state == State::Created) {
        ++t->suspend;
        put_field32(t, thread_field::suspend, static_cast<uint32_t>(t->suspend));
    } else {
        rt::fatal(&c, "OSSuspendThread on another thread that has started (%08X): not supported yet", t->guest);
    }
    c.r[3] = static_cast<uint32_t>(before);
}

// BOOL OSJoinThread(OSThread*, int* result)
void OSJoinThread(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSJoinThread");
    const uint32_t out = c.r[4];
    if (t->detached || t->state == State::Dead) {
        c.r[3] = 0;
        return;
    }
    while (t->state != State::Exited && t->state != State::Dead) wait(lk, t->joiners, "OSJoinThread on", t->guest);
    if (t->state == State::Dead) {  // detached while we waited
        c.r[3] = 0;
        return;
    }
    if (out) rt::poke32(out, t->exit_value);
    t->state = State::Dead;
    put_state(t);
    c.r[3] = 1;
}

void OSDetachThread(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSDetachThread");
    t->detached = true;
    rt::poke8(t->guest + thread_field::attr, static_cast<uint8_t>(rt::peek8(t->guest + thread_field::attr) | kDetached));
    if (t->state == State::Exited) t->state = State::Dead;
    wake_all(t->joiners);
}

[[noreturn]] void OSExitThread(rt::Cpu& c) { throw ThreadExit{c.r[3]}; }

// The calling thread's own state, read without the lock: its core changes
// only while it isn't running, and only it sets its specific values (the
// game calls these thousands of times a frame; the lock made them a fifth
// of its threads' time, waiting for each other).
void OSGetCurrentThread(rt::Cpu& c) {
    c.r[3] = current()->guest;
}

void OSIsThreadTerminated(rt::Cpu& c) {
    auto lk = lock();
    const Thread* t = thread_arg(c, c.r[3], "OSIsThreadTerminated");
    c.r[3] = t->state == State::Exited || t->state == State::Dead;
}

void OSIsThreadSuspended(rt::Cpu& c) {
    auto lk = lock();
    c.r[3] = thread_arg(c, c.r[3], "OSIsThreadSuspended")->suspend > 0;
}

// BOOL OSSetThreadPriority(OSThread*, int32_t)
void OSSetThreadPriority(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSSetThreadPriority");
    const int32_t p = static_cast<int32_t>(c.r[4]);
    if (p < 0 || p > 31) {
        c.r[3] = 0;
        return;
    }
    t->priority = p;
    put_field32(t, thread_field::priority, static_cast<uint32_t>(p));
    put_field32(t, thread_field::base_priority, static_cast<uint32_t>(p));
    dispatch();
    c.r[3] = 1;
}

void OSGetThreadPriority(rt::Cpu& c) {
    auto lk = lock();
    c.r[3] = static_cast<uint32_t>(thread_arg(c, c.r[3], "OSGetThreadPriority")->priority);
}

// BOOL OSSetThreadAffinity(OSThread*, uint32_t)
void OSSetThreadAffinity(rt::Cpu& c) {
    auto lk = lock();
    const uint32_t a = c.r[4] & kAffinityAny;
    if (a == 0) {
        c.r[3] = 0;
        return;
    }
    Thread* t = find(c.r[3]);
    if (!t) {
        // The game sets the affinity of a thread object it has cleared and
        // not yet created (and ignores the answer). Only the object's
        // attribute byte changes, as on the console; OSCreateThread's own
        // attributes decide later. Said once, in case it matters.
        static bool said = false;
        if (!said) rt::log("OSSetThreadAffinity on %08X before it is created: the object's attributes set", c.r[3]);
        said = true;
        rt::poke8(c.r[3] + thread_field::attr,
                  static_cast<uint8_t>((rt::peek8(c.r[3] + thread_field::attr) & ~kAffinityAny) | a));
        c.r[3] = 1;
        return;
    }
    t->affinity = a;
    rt::poke8(t->guest + thread_field::attr,
              static_cast<uint8_t>((rt::peek8(t->guest + thread_field::attr) & ~kAffinityAny) | a));
    dispatch();
    c.r[3] = 1;
}

void OSGetThreadAffinity(rt::Cpu& c) {
    auto lk = lock();
    c.r[3] = thread_arg(c, c.r[3], "OSGetThreadAffinity")->affinity;
}

void OSSetThreadSpecific(rt::Cpu& c) {
    if (c.r[3] >= 16) rt::fatal(&c, "OSSetThreadSpecific(%u): there are 16", c.r[3]);
    Thread* t = current();
    t->specific[c.r[3]] = c.r[4];
    put_field32(t, thread_field::specific + 4 * c.r[3], c.r[4]);
}

void OSGetThreadSpecific(rt::Cpu& c) {
    if (c.r[3] >= 16) rt::fatal(&c, "OSGetThreadSpecific(%u): there are 16", c.r[3]);
    c.r[3] = current()->specific[c.r[3]];
}

void OSSetThreadName(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSSetThreadName");
    t->name = c.r[4];
    put_field32(t, thread_field::name, c.r[4]);
}

void OSGetThreadName(rt::Cpu& c) {
    auto lk = lock();
    c.r[3] = thread_arg(c, c.r[3], "OSGetThreadName")->name;
}

// The previous callback.
void OSSetThreadCleanupCallback(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSSetThreadCleanupCallback");
    const uint32_t old = t->cleanup;
    t->cleanup = c.r[4];
    put_field32(t, thread_field::cleanup, c.r[4]);
    c.r[3] = old;
}

void OSSetThreadDeallocator(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = thread_arg(c, c.r[3], "OSSetThreadDeallocator");
    const uint32_t old = t->deallocator;
    t->deallocator = c.r[4];
    put_field32(t, thread_field::deallocator, c.r[4]);
    c.r[3] = old;
}

// BOOL OSSetThreadCancelState(BOOL): the previous state. Threads are never
// cancelled here (OSCancelThread isn't provided), so this only records it.
void OSSetThreadCancelState(rt::Cpu& c) {
    auto lk = lock();
    Thread* t = current();
    const bool before = !t->cancel_disabled;
    t->cancel_disabled = c.r[3] == 0;
    c.r[3] = before;
}

void OSYieldThread(rt::Cpu&) { yield(); }

// void OSSleepTicks(OSTime ticks)
void OSSleepTicks(rt::Cpu& c) {
    const int64_t ticks = static_cast<int64_t>(uint64_t{c.r[3]} << 32 | c.r[4]);
    if (ticks <= 0) return yield();
    const auto ns = std::chrono::nanoseconds(static_cast<int64_t>(static_cast<double>(ticks) * 1e9 / kTimerHz));
    sleep_until(Clock::now() + ns);
}

void OSGetCoreId(rt::Cpu& c) {
    c.r[3] = static_cast<uint32_t>(current()->core);
}
void OSGetCoreCount(rt::Cpu& c) { c.r[3] = kCores; }
void OSGetMainCoreId(rt::Cpu& c) { c.r[3] = kMainCore; }
void OSIsMainCore(rt::Cpu& c) {
    c.r[3] = current()->core == kMainCore;
}

// The number of threads that exist and haven't been joined or ended detached.
void OSCheckActiveThreads(rt::Cpu& c) {
    auto lk = lock();
    uint32_t n = 0;
    for (const auto& t : g_all)
        if (!t->system && t->state != State::Dead) ++n;
    c.r[3] = n;
}

// Interrupts.
void OSDisableInterrupts(rt::Cpu& c) { c.r[3] = disable_interrupts(); }
void OSEnableInterrupts(rt::Cpu& c) {
    const bool before = interrupts_enabled();
    restore_interrupts(true);
    c.r[3] = before;
}
void OSRestoreInterrupts(rt::Cpu& c) {
    const bool before = interrupts_enabled();
    restore_interrupts(c.r[3] != 0);
    c.r[3] = before;
}
void OSIsInterruptEnabled(rt::Cpu& c) { c.r[3] = interrupts_enabled(); }

const rt::NativeEntry kThreads[] = {
    {"coreinit", "OSCreateThread", OSCreateThread},
    {"coreinit", "OSCreateThreadType", OSCreateThreadType},
    {"coreinit", "OSResumeThread", OSResumeThread},
    {"coreinit", "OSSuspendThread", OSSuspendThread},
    {"coreinit", "OSJoinThread", OSJoinThread},
    {"coreinit", "OSDetachThread", OSDetachThread},
    {"coreinit", "OSExitThread", OSExitThread},
    {"coreinit", "OSGetCurrentThread", OSGetCurrentThread},
    {"coreinit", "OSIsThreadTerminated", OSIsThreadTerminated},
    {"coreinit", "OSIsThreadSuspended", OSIsThreadSuspended},
    {"coreinit", "OSSetThreadPriority", OSSetThreadPriority},
    {"coreinit", "OSGetThreadPriority", OSGetThreadPriority},
    {"coreinit", "OSSetThreadAffinity", OSSetThreadAffinity},
    {"coreinit", "OSGetThreadAffinity", OSGetThreadAffinity},
    {"coreinit", "OSSetThreadSpecific", OSSetThreadSpecific},
    {"coreinit", "OSGetThreadSpecific", OSGetThreadSpecific},
    {"coreinit", "OSSetThreadName", OSSetThreadName},
    {"coreinit", "OSGetThreadName", OSGetThreadName},
    {"coreinit", "OSSetThreadCleanupCallback", OSSetThreadCleanupCallback},
    {"coreinit", "OSSetThreadDeallocator", OSSetThreadDeallocator},
    {"coreinit", "OSSetThreadCancelState", OSSetThreadCancelState},
    {"coreinit", "OSYieldThread", OSYieldThread},
    {"coreinit", "OSSleepTicks", OSSleepTicks},
    {"coreinit", "OSGetCoreId", OSGetCoreId},
    {"coreinit", "OSGetCoreCount", OSGetCoreCount},
    {"coreinit", "OSGetMainCoreId", OSGetMainCoreId},
    {"coreinit", "OSIsMainCore", OSIsMainCore},
    {"coreinit", "OSCheckActiveThreads", OSCheckActiveThreads},
    {"coreinit", "OSDisableInterrupts", OSDisableInterrupts},
    {"coreinit", "OSEnableInterrupts", OSEnableInterrupts},
    {"coreinit", "OSRestoreInterrupts", OSRestoreInterrupts},
    {"coreinit", "OSIsInterruptEnabled", OSIsInterruptEnabled},
};

// The switch point at every native call: after it, once. (One before it as
// well cost a second check on every one of the game's tens of thousands of
// calls a frame, and switched no sooner: a thread made ready while this one
// ran guest code is switched to at the end of the call either way.)
void after_native(rt::Cpu& c) { preempt(c); }

// Poll loops give the core to an equal or better thread: on the console a
// loop waiting for another thread on the same core only ends that way.
void on_idle(rt::Cpu&) { yield(); }

}  // namespace

// A new thread's registers as Cafe OS starts them. The paired-single
// quantisation registers GQR2-5 hold the fast-cast formats (unsigned and
// signed 8- and 16-bit, unscaled): the game's code loads 16-bit angles and
// the like through them on threads that never set them (its audio thread
// sets the same four itself); with them zero, those loads read floats and
// the game's cloth simulation diverged to NaN. **Unconfirmed** on a
// console: what fits the game's code.
void init_context(rt::Cpu& c) {
    c.gqr[2] = 0x00040004;  // u8
    c.gqr[3] = 0x00050005;  // u16
    c.gqr[4] = 0x00060006;  // s8
    c.gqr[5] = 0x00070007;  // s16
}

std::unique_lock<std::mutex> lock() { return std::unique_lock(g_lock); }

Thread* current() { return tl_thread; }
uint32_t guest_of(const Thread* t) { return t->guest; }
int core_of(const Thread* t) { return t->core; }
int priority_of(const Thread* t) { return t->priority; }

Thread* find(uint32_t guest) {
    const auto it = g_by_guest.find(guest);
    return it == g_by_guest.end() ? nullptr : it->second;
}

bool wait(std::unique_lock<std::mutex>& lk, WaitQueue& q, const char* what, uint32_t object,
          std::optional<Clock::time_point> deadline) {
    Thread* t = current();
    if (!t) rt::fatal(nullptr, "a wait (%s %08X) outside any guest thread", what, object);
    t->state = State::Waiting;
    t->what = what;
    t->object = object;
    t->woken = false;
    t->queue = &q;
    put_state(t);
    q.waiting.push_back(t);
    release(t);
    bool timed_out = false;
    if (deadline) {
        ++g_timed;
        while (!t->woken) {
            if (t->cv.wait_until(lk, *deadline) == std::cv_status::timeout && !t->woken) {
                std::erase(q.waiting, t);
                t->queue = nullptr;
                timed_out = true;
                make_ready(t);
                break;
            }
        }
        --g_timed;
    } else {
        check_hang();
        while (!t->woken) t->cv.wait(lk);
    }
    wait_granted(lk, t);
    return !timed_out;
}

Thread* wake_one(WaitQueue& q) {
    if (q.waiting.empty()) return nullptr;
    auto best = q.waiting.begin();
    for (auto it = q.waiting.begin(); it != q.waiting.end(); ++it)
        if ((*it)->priority < (*best)->priority) best = it;
    Thread* t = *best;
    q.waiting.erase(best);
    t->queue = nullptr;
    t->woken = true;
    make_ready(t);
    t->cv.notify_one();
    return t;
}

unsigned wake_all(WaitQueue& q) {
    unsigned n = 0;
    while (wake_one(q)) ++n;
    return n;
}

void expect_external(int delta) { g_external += delta; }

// A switch point while the game is paused: the core is given up until it resumes.
void park(Thread* t) {
    auto lk = lock();
    if (!g_pause.load() || t->core < 0) return;
    const State before = t->state;
    release(t);
    ++g_parked;
    g_resume.wait(lk, [] { return !g_pause.load(); });
    --g_parked;
    make_ready(t);
    wait_granted(lk, t);
    t->state = before;
}

void preempt(rt::Cpu&) {
    Thread* t = tl_thread;
    if (g_pause.load(std::memory_order_relaxed) && t) park(t);
    if (g_ready_count.load(std::memory_order_relaxed) == 0) return;
    if (!t || !t->interrupts) return;
    // Nothing better waits for this core (its core and priority change only
    // while it isn't running): no need of the lock.
    if (const int core = t->core; core >= 0 && core < kCores && g_ready_best[core].load(std::memory_order_relaxed) >= t->priority) return;
    auto lk = lock();
    if (t->core < 0) return;
    for (const Thread* r : g_ready) {
        if (may_run_on(r, t->core) && r->priority < t->priority) {
            release(t);
            make_ready(t);
            wait_granted(lk, t);
            return;
        }
    }
}

void yield() {
    Thread* t = tl_thread;
    if (t && g_pause.load(std::memory_order_relaxed)) park(t);
    if (!t || g_ready_count.load(std::memory_order_relaxed) == 0) return;
    if (const int core = t->core; core >= 0 && core < kCores && g_ready_best[core].load(std::memory_order_relaxed) > t->priority) return;
    auto lk = lock();
    for (const Thread* r : g_ready) {
        if (may_run_on(r, t->core) && r->priority <= t->priority) {
            release(t);
            make_ready(t);
            wait_granted(lk, t);
            return;
        }
    }
}

// The host's sleeps wake up to a millisecond or two late (Windows, even at
// its 1 ms timer resolution): a wait for the next refresh, a fraction of a
// millisecond away, lost a millisecond a frame. Slept until shortly before,
// then yielding until the time.
void precise_sleep_until(Clock::time_point when) {
    constexpr auto kMargin = std::chrono::microseconds(1500);
    for (;;) {
        const auto now = Clock::now();
        if (now >= when) return;
        if (when - now > kMargin) std::this_thread::sleep_until(when - kMargin);
        else std::this_thread::yield();
    }
}

void sleep_until(Clock::time_point when) {
    Thread* t = tl_thread;
    auto lk = lock();
    t->state = State::Sleeping;
    put_state(t);
    ++g_sleepers;
    release(t);
    lk.unlock();
    precise_sleep_until(when);
    lk.lock();
    --g_sleepers;
    make_ready(t);
    wait_granted(lk, t);
}

void outside(void (*work)(void*), void* arg) {
    Thread* t = tl_thread;
    if (!t) {
        work(arg);
        return;
    }
    auto lk = lock();
    t->state = State::Sleeping;
    put_state(t);
    ++g_sleepers;
    release(t);
    lk.unlock();
    work(arg);
    lk.lock();
    --g_sleepers;
    make_ready(t);
    wait_granted(lk, t);
}

bool disable_interrupts() {
    Thread* t = tl_thread;
    const bool before = t->interrupts;
    t->interrupts = false;
    return before;
}

void restore_interrupts(bool enabled) {
    tl_thread->interrupts = enabled;
    if (enabled && rt::thread_cpu()) preempt(*rt::thread_cpu());
}

bool interrupts_enabled() { return tl_thread->interrupts; }

// QILIN_PROFILE=1: where the game's time goes. Every millisecond the
// sampler looks at each guest thread that holds a core and counts the
// function its last call was made from (the Cpu's LR: the caller of what
// runs now, or the guest function that called into the runtime); every ten
// seconds the busiest are logged, with each thread's share of the samples.
// QILIN_PROFILE's sampler: each running thread's host instruction pointer,
// a thousand times a second, as the lifted function it is in (the time a
// thread spends in a host function, a Cafe OS call say, counted against the
// lifted function that called it, from the Cpu's lr).
namespace {
// printf into a string (runtime code: no std::format, which the oldest macOS
// the runtime runs on lacks: CMakeLists.txt).
std::string text(const char* format, ...) QILIN_PRINTF(1, 2);
std::string text(const char* format, ...) {
    va_list args;
    va_start(args, format);
    char small[256];
    va_list again;
    va_copy(again, args);
    const int n = std::vsnprintf(small, sizeof small, format, args);
    va_end(args);
    std::string out;
    if (n >= 0 && size_t(n) < sizeof small) {
        out = small;
    } else if (n > 0) {
        out.resize(size_t(n) + 1);
        std::vsnprintf(out.data(), out.size(), format, again);
        out.resize(size_t(n));
    }
    va_end(again);
    return out;
}
std::string thread_name(const Thread* t) { return t->system ? t->label : text("thread %u", t->id); }
#if !defined(_WIN32)
thread_local Thread* tl_sampled = nullptr;
constexpr int kSampleSignal = SIGPROF;
void on_sample(int, siginfo_t*, void* context) {
    if (Thread* t = tl_sampled) {
#if defined(__APPLE__) && defined(__x86_64__)
        t->sampled_pc.store(uintptr_t(static_cast<ucontext_t*>(context)->uc_mcontext->__ss.__rip), std::memory_order_release);
#elif defined(__APPLE__) && defined(__aarch64__)
        t->sampled_pc.store(uintptr_t(static_cast<ucontext_t*>(context)->uc_mcontext->__ss.__pc), std::memory_order_release);
#elif defined(__x86_64__)
        t->sampled_pc.store(uintptr_t(static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]), std::memory_order_release);
#elif defined(__aarch64__)
        t->sampled_pc.store(uintptr_t(static_cast<ucontext_t*>(context)->uc_mcontext.pc), std::memory_order_release);
#else
        (void)context;
        t->sampled_pc.store(1, std::memory_order_release);
#endif
    }
}
#endif
bool g_profiling = false;
void note_host_thread(Thread* t) {
    if (!g_profiling) return;
#if defined(_WIN32)
    if (!t->host)
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->host,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
#else
    t->host = pthread_self();
    t->has_host = true;
    tl_sampled = t;
#endif
}
// Where the executable's image starts (host addresses in the profile are from here).
uintptr_t image_base() {
#if defined(_WIN32)
    return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
#else
    return 0;  // not position-independent: addresses are the symbols' own
#endif
}
// The host pc of a thread (0: not sampled).
uintptr_t sample_pc(Thread* t) {
#if defined(_WIN32)
    if (!t->host || SuspendThread(t->host) == DWORD(-1)) return 0;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    uintptr_t pc = 0;
#if defined(_M_X64) || defined(__x86_64__)
    if (GetThreadContext(t->host, &ctx)) pc = uintptr_t(ctx.Rip);
#elif defined(_M_ARM64)
    if (GetThreadContext(t->host, &ctx)) pc = uintptr_t(ctx.Pc);
#endif
    ResumeThread(t->host);
    return pc;
#else
    if (!t->has_host) return 0;
    t->sampled_pc.store(0, std::memory_order_relaxed);
    if (pthread_kill(t->host, kSampleSignal) != 0) return 0;
    for (int i = 0; i < 2000; ++i) {  // the handler runs within microseconds
        if (const uintptr_t pc = t->sampled_pc.load(std::memory_order_acquire)) return pc;
        std::this_thread::yield();
    }
    return 0;
#endif
}

// Host threads sampled too (profile_host_thread): the renderer's, say.
// Windows only for now.
#if defined(_WIN32)
std::mutex g_host_mutex;
std::vector<std::pair<std::string, HANDLE>> g_host_threads;
std::map<std::pair<std::string, uintptr_t>, uint64_t> g_host_samples;  // (thread, pc from the image's start, 16-byte aligned)
std::map<std::string, uint64_t> g_host_ticks;
void sample_host_threads() {
    const std::lock_guard g(g_host_mutex);
    for (const auto& [name, h] : g_host_threads) {
        if (SuspendThread(h) == DWORD(-1)) continue;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        uintptr_t pc = 0;
#if defined(_M_X64) || defined(__x86_64__)
        if (GetThreadContext(h, &ctx)) pc = uintptr_t(ctx.Rip);
#elif defined(_M_ARM64)
        if (GetThreadContext(h, &ctx)) pc = uintptr_t(ctx.Pc);
#endif
        ResumeThread(h);
        ++g_host_ticks[name];
        if (pc) ++g_host_samples[{name, (pc - image_base()) & ~uintptr_t{15}}];
    }
}
void report_host_threads() {
    const std::lock_guard g(g_host_mutex);
    for (const auto& [name, ticks] : g_host_ticks) {
        std::vector<std::pair<uint64_t, uintptr_t>> v;
        for (const auto& [k, n] : g_host_samples)
            if (k.first == name) v.push_back({n, k.second});
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 25; ++i) {
            const uintptr_t pc = image_base() + v[i].second;
            HMODULE m = nullptr;
            char path[MAX_PATH] = "?";
            const char* module = nullptr;
            uintptr_t at = v[i].second;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(pc), &m) && m &&
                m != reinterpret_cast<HMODULE>(image_base())) {
                GetModuleFileNameA(m, path, sizeof path);
                const char* slash = std::strrchr(path, '\\');
                module = slash ? slash + 1 : path;
                at = pc - reinterpret_cast<uintptr_t>(m);
            }
            rt::log("profile: %s thread: %5.1f%%  %s +%llX", name.c_str(), 100.0 * double(v[i].first) / double(ticks), module ? module : "host code at",
                    static_cast<unsigned long long>(at));
        }
    }
    g_host_samples.clear();
    g_host_ticks.clear();
}
#endif

}  // namespace

void profile_host_thread(const char* name) {
#if defined(_WIN32)
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0)) return;
    const std::lock_guard g(g_host_mutex);
    g_host_threads.push_back({name, h});
#else
    (void)name;
#endif
}

static void profile_main(void*) {
#if !defined(_WIN32)
    struct sigaction sa{};
    sa.sa_sigaction = on_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(kSampleSignal, &sa, nullptr);
#endif
    std::map<uint32_t, uint64_t> by_function, by_caller;
    std::map<uintptr_t, uint64_t> by_host;  // host code, by 256-byte block from the executable's start
    std::map<std::string, uint64_t> by_thread, by_ready, by_owner, by_wait;  // running; ready but waiting for a core
    uint64_t ticks = 0, busy = 0, outside = 0;
    auto last = std::chrono::steady_clock::now();
    std::vector<std::pair<Thread*, uint32_t>> running;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ++ticks;
        running.clear();
        {
            const std::lock_guard g(g_lock);
            for (const auto& t : g_all) {
                if (t->state == State::Running && t->cpu) running.push_back({t.get(), t->cpu->lr});
                if (t->core >= 0 && g_owner[t->core] == t.get())
                    ++by_owner[text("core %d: %s (%s)", t->core, thread_name(t.get()).c_str(), t->state == State::Running ? "running" : "not running")];
                if (t->state == State::Waiting || t->state == State::Sleeping)
                    ++by_wait[text("%s %s %08X", thread_name(t.get()).c_str(), t->state == State::Sleeping ? "sleeping/outside" : t->what, t->object)];
                if (t->state == State::Ready) ++by_ready[t->system ? t->label : text("thread %u (cores %x, priority %d)", t->id, t->affinity, t->priority)];
            }
        }
        // QILIN_PROFILE_THREAD=n: the functions of guest thread n alone (the threads' shares still all).
        static const long only = [] {
            const char* e = std::getenv("QILIN_PROFILE_THREAD");
            return e && *e ? std::strtol(e, nullptr, 10) : -1L;
        }();
#if defined(_WIN32)
        sample_host_threads();
#endif
        for (const auto& [t, lr] : running) {
            if (only >= 0 && (t->system || long(t->id) != only)) {
                ++by_thread[thread_name(t)];
                ++busy;
                continue;
            }
            const uintptr_t last_pc = sample_pc(t);
            const uint32_t f = rt::function_at_host(last_pc);
            if (f) {
                ++by_function[f];
            } else {  // in a host function: the lifted function that called it
                ++by_caller[rt::function_containing(lr)];
                if (const uintptr_t pc = last_pc) ++by_host[(pc - image_base()) & ~uintptr_t{15}];
                ++outside;
            }
            ++by_thread[thread_name(t)];
            ++busy;
        }
        if (std::chrono::steady_clock::now() - last < std::chrono::seconds(10)) continue;
        last = std::chrono::steady_clock::now();
        std::string line = text("profile: %llu samples in %llu ms (threads running at once, on average: %.2f; %.0f%% in host functions); by thread:",
                                static_cast<unsigned long long>(busy), static_cast<unsigned long long>(ticks), ticks ? double(busy) / double(ticks) : 0.0,
                                100.0 * double(outside) / double(busy ? busy : 1));
        for (const auto& [name, n] : by_thread) line += text(" %s %.0f%%", name.c_str(), 100.0 * double(n) / double(busy ? busy : 1));
        rt::log("%s", line.c_str());
        {
            std::string ready = "profile: waiting for a core (share of the time):";
            for (const auto& [name, n] : by_ready) ready += text(" %s %.0f%%", name.c_str(), 100.0 * double(n) / double(ticks ? ticks : 1));
            rt::log("%s", ready.c_str());
            std::string owners = "profile: the cores held by:";
            for (const auto& [name, n] : by_owner) owners += text(" [%s %.0f%%]", name.c_str(), 100.0 * double(n) / double(ticks ? ticks : 1));
            rt::log("%s", owners.c_str());
            std::vector<std::pair<uint64_t, std::string>> w;
            for (const auto& [name, n] : by_wait) w.push_back({n, name});
            std::sort(w.rbegin(), w.rend());
            std::string waits = "profile: waiting:";
            for (size_t i = 0; i < w.size() && i < 60; ++i) waits += text(" [%s %.0f%%]", w[i].second.c_str(), 100.0 * double(w[i].first) / double(ticks ? ticks : 1));
            rt::log("%s", waits.c_str());
        }
        auto top = [&](const std::map<uint32_t, uint64_t>& m, const char* what, size_t count) {
            std::vector<std::pair<uint64_t, uint32_t>> v;
            for (const auto& [f, n] : m) v.push_back({n, f});
            std::sort(v.rbegin(), v.rend());
            for (size_t i = 0; i < v.size() && i < count; ++i)
                rt::log("profile:   %5.1f%%  %s fn_%08X", 100.0 * double(v[i].first) / double(busy ? busy : 1), what, v[i].second);
        };
        top(by_function, "in", 25);
        top(by_caller, "in a host function called from", 10);
#if defined(_WIN32)
        report_host_threads();
#endif
        {  // the host code itself, by its address from the executable's start (look it up in windwakerhd.map)
            std::vector<std::pair<uint64_t, uintptr_t>> v;
            for (const auto& [a, n] : by_host) v.push_back({n, a});
            std::sort(v.rbegin(), v.rend());
            for (size_t i = 0; i < v.size() && i < 15; ++i)
            {
#if defined(_WIN32)
                // Code outside the executable: the module it's in, and where in it.
                const uintptr_t pc = image_base() + v[i].second;
                HMODULE m = nullptr;
                char name[MAX_PATH] = "?";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCSTR>(pc), &m) && m && m != reinterpret_cast<HMODULE>(image_base())) {
                    GetModuleFileNameA(m, name, sizeof name);
                    const char* base = std::strrchr(name, '\\');
                    rt::log("profile:   %5.1f%%  host code in %s at +%llX", 100.0 * double(v[i].first) / double(busy ? busy : 1), base ? base + 1 : name,
                            static_cast<unsigned long long>(pc - reinterpret_cast<uintptr_t>(m)));
                    continue;
                }
#endif
                rt::log("profile:   %5.1f%%  host code at +%08llX", 100.0 * double(v[i].first) / double(busy ? busy : 1),
                        static_cast<unsigned long long>(v[i].second));
            }
        }
        by_function.clear(), by_caller.clear(), by_host.clear(), by_thread.clear(), by_ready.clear(), by_owner.clear(), by_wait.clear(), ticks = busy = outside = 0;
    }
}

void adopt_main(rt::Cpu& c, uint32_t guest, uint32_t stack_low, uint32_t stack_high) {
    if (const char* p = std::getenv("QILIN_PROFILE"); p && *p && *p != '0') {
        g_profiling = true;
        start_host_thread(profile_main, nullptr);
    }
    auto lk = lock();
    Thread* t = new_thread();
    t->cpu = &c;
    t->guest = guest;
    t->stack_top = stack_high;
    t->stack_bottom = stack_low;
    t->priority = 16;
    t->affinity = 1u << kMainCore;
    g_by_guest[guest] = t;
    std::memset(rt::guest_ptr(guest), 0, kThreadSize);
    rt::poke32(guest + thread_field::tag, kThreadTag);
    rt::poke8(guest + thread_field::attr, static_cast<uint8_t>(t->affinity));
    rt::poke16(guest + thread_field::id, static_cast<uint16_t>(t->id));
    rt::poke32(guest + thread_field::priority, 16);
    rt::poke32(guest + thread_field::base_priority, 16);
    rt::poke32(guest + thread_field::stack_start, stack_high);
    rt::poke32(guest + thread_field::stack_end, stack_low);
    g_owner[kMainCore] = t;
    t->core = kMainCore;
    t->state = State::Running;
    put_state(t);
    tl_thread = t;
    note_host_thread(t);
    rt::set_thread_cpu(&c);
}

Thread* create_system_thread(const char* name, int priority, uint32_t affinity, void (*body)(rt::Cpu&, void*), void* arg,
                             uint32_t stack_size) {
    const uint32_t guest = system_alloc(kThreadSize, 8);
    const uint32_t stack = system_alloc(stack_size, 16);
    auto lk = lock();
    Thread* t = new_thread();
    t->guest = guest;
    t->label = name;
    t->system = true;
    t->body = body;
    t->body_arg = arg;
    t->priority = priority;
    t->affinity = affinity;
    t->detached = true;
    t->stack_bottom = stack;
    t->stack_top = stack + stack_size;
    g_by_guest[guest] = t;
    rt::poke32(guest + thread_field::tag, kThreadTag);
    rt::poke32(guest + thread_field::stack_start, t->stack_top);
    rt::poke32(guest + thread_field::stack_end, stack);
    t->suspend = 0;
    make_ready(t);
    start_host_thread(thread_main, t);
    return t;
}

void request_pause(bool on) {
    auto lk = lock();
    g_pause.store(on);
    if (!on) g_resume.notify_all();
}

bool parked() {
    auto lk = lock();
    for (const Thread* o : g_owner)
        if (o) return false;
    return true;
}

void start_host(void (*fn)(void*), void* arg) { start_host_thread(fn, arg); }

std::string describe_threads() {
    auto lk = lock();
    return describe_locked();
}

uint32_t system_alloc(uint32_t size, uint32_t align) {
    const std::lock_guard g(g_system_mutex);
    const uint32_t at = (g_system_next + align - 1) & ~(align - 1);
    if (at + size > rt::kNativeBase || at + size < at)
        rt::fatal(nullptr, "the runtime's own guest memory is used up (asked for %u bytes)", size);
    rt::map(at, size);
    g_system_next = at + size;
    std::memset(rt::guest_ptr(at), 0, size);
    return at;
}

void set_small_data(uint32_t r2, uint32_t r13) {
    g_sda2 = r2;
    g_sda = r13;
}

void provide_threads() {
    rt::provide(kThreads);
    rt::set_native_hooks(nullptr, after_native);
    rt::set_idle(on_idle);
}

}  // namespace windwaker::kernel
