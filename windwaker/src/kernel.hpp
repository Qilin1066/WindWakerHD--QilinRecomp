// The scheduler: guest threads on host threads, with Cafe OS's rules where a
// program can see them.
//
// The Wii U has three cores, and Cafe OS runs one thread at a time on each,
// by priority (0 is the highest, 31 the lowest), without time slices: a
// thread runs until it waits, yields, or a thread of higher priority on its
// core becomes ready. Programs rely on that: two threads that share a core
// never run at once, and making a higher-priority thread ready (resuming it,
// signalling what it waits for) switches to it before the call returns.
//
// Here each guest thread is a host thread, and each guest core a token: a
// thread runs guest code only while it holds a core its affinity allows.
// Waiting, sleeping and yielding give the core up; it goes to the
// highest-priority ready thread that may use it (the longest waiting among
// equals). A switch to a higher-priority thread happens at the points where
// Cafe OS would make one that matter to a program: in every call into the
// system (before and after it) and at the back edge of every poll loop. What
// is not modelled: preemption in the middle of a program's own code (a thread
// that never calls the system and never polls keeps its core), and the time
// a thread takes (no run quanta).
//
// The threads API (OSCreateThread and the rest) is in kernel.cpp with the
// scheduler; the synchronisation objects are in sync.cpp, the alarms in
// alarm.cpp. All guest synchronisation objects live under the scheduler's one
// lock, as a uniprocessor kernel's do. They are short operations; the lock is
// never held while guest code runs.
//
// Runtime code: no std::format.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>

#include "qilin/rt/cpu.hpp"

namespace windwaker::kernel {

inline constexpr int kCores = 3;
inline constexpr int kMainCore = 1;
inline constexpr uint32_t kAffinityAny = 7, kDetached = 8;

// OSThread is 0x6A0 bytes; what the runtime keeps in it (the rest is host-side).
inline constexpr uint32_t kThreadSize = 0x6A0, kThreadTag = 0x74487244;  // 'tHrD'
namespace thread_field {
inline constexpr uint32_t context_tag = 0x000, tag = 0x320, state = 0x324, attr = 0x325, id = 0x326,
                          suspend = 0x328, priority = 0x32C, base_priority = 0x330, exit_value = 0x334,
                          stack_start = 0x394, stack_end = 0x398, entry = 0x39C, specific = 0x57C,
                          name = 0x5C0, cleanup = 0x5CC, deallocator = 0x5D0;
}

struct Thread;

// Threads waiting for something: woken highest priority first, the longest
// waiting first among equals.
struct WaitQueue {
    std::deque<Thread*> waiting;
    bool empty() const { return waiting.empty(); }
};

// The scheduler's lock: every operation on guest threads and synchronisation
// objects holds it.
std::unique_lock<std::mutex> lock();

using Clock = std::chrono::steady_clock;

// --- With the lock held ----------------------------------------------------

Thread* current();                 // the calling host thread's guest thread (nullptr: not a guest thread)
uint32_t guest_of(const Thread* t); // its OSThread's address
Thread* find(uint32_t guest);       // by OSThread address; nullptr if there's no such thread
int core_of(const Thread* t);       // the core it holds (-1 if none)
int priority_of(const Thread* t);

// Waits on `q`, giving up the core, until woken or (with a deadline) the
// deadline passes. Returns false on a timeout. `what` and `object` name the
// wait, for the report if every thread ends up waiting.
bool wait(std::unique_lock<std::mutex>& lk, WaitQueue& q, const char* what, uint32_t object,
          std::optional<Clock::time_point> deadline = std::nullopt);
// Wakes the first waiter (nullptr if none) or all of them. The woken become
// ready; whoever has the higher priority runs at the caller's next switch point.
Thread* wake_one(WaitQueue& q);
unsigned wake_all(WaitQueue& q);
// Something outside the guest (a host timer, a host I/O request) will wake a
// thread later: while any such is pending, every thread waiting is not a hang.
void expect_external(int delta);

// --- Without the lock --------------------------------------------------------

// The switch points: a thread of higher priority ready on this core runs now.
void preempt(qilin::rt::Cpu& c);
// Gives the core to a ready thread of equal or higher priority, if there is one.
void yield();
void sleep_until(Clock::time_point t);
// Host work that stands for something the console does beside the CPU (the
// GPU carrying out a frame): the core is given up while `work` runs, so the
// threads that share it run meanwhile, then taken back.
void outside(void (*work)(void*), void* arg);

// QILIN_PROFILE: the calling host thread (not a guest's) is sampled too, its
// host code reported under `name` (Windows).
void profile_host_thread(const char* name);

// Pausing the game (the settings menu): every guest thread stops at its next
// switch point and waits there until the pause ends. parked() says when no
// guest code runs any more (every core free).
void request_pause(bool on);
bool parked();

// Starts a host thread with a stack large enough for lifted code (16 MB).
void start_host(void (*fn)(void*), void* arg);

// Interrupts: while a thread has them disabled, nothing preempts it.
bool disable_interrupts();  // returns whether they were enabled
void restore_interrupts(bool enabled);
bool interrupts_enabled();

// OSExitThread unwinds the guest's stack to the thread's start with this.
struct ThreadExit {
    uint32_t value;
};

// A new thread's registers as Cafe OS starts them (the GQRs' fast-cast formats).
void init_context(qilin::rt::Cpu& c);
// The calling host thread becomes the main guest thread: core 1, priority 16.
void adopt_main(qilin::rt::Cpu& c, uint32_t guest, uint32_t stack_low, uint32_t stack_high);

// Starts a host thread that runs as a guest thread of the runtime's own (the
// alarm handlers): `body` runs holding a core its affinity allows, on a
// stack of `stack_size` bytes of system memory. Its priority may be above
// any a program can give (below 0).
Thread* create_system_thread(const char* name, int priority, uint32_t affinity, void (*body)(qilin::rt::Cpu&, void*),
                             void* arg, uint32_t stack_size);

// The native thread functions, for provide_cafe().
void provide_threads();

// A one-line description of every thread, for a report.
std::string describe_threads();

// Guest memory the runtime owns (the main thread's OSThread, system threads'
// stacks): [0x01000000, kNativeBase). Bump-allocated, never freed.
uint32_t system_alloc(uint32_t size, uint32_t align = 16);

// The small-data bases every thread starts with (from the file information).
void set_small_data(uint32_t r2, uint32_t r13);

}  // namespace windwaker::kernel
