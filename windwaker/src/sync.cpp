// coreinit's synchronisation objects: mutexes, condition variables, events,
// semaphores, message queues, fast mutexes and conditions, spin locks.
//
// Each object is the guest's own structure (it allocates it; the sizes are
// Cafe OS's), keyed by its address. The waiting and the bookkeeping are on the
// host, under the scheduler's lock; the guest structure gets its tag and name,
// and the fields a program might read directly (an event's value, a
// semaphore's count, a queue's first message and count).
#include <atomic>
#include <cstring>
#include <optional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "cafe.hpp"
#include "fs.hpp"
#include "kernel.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;
using kernel::Thread;
using kernel::WaitQueue;

namespace {

constexpr uint32_t kMutexTag = 0x6D557458, kCondTag = 0x634E6456, kEventTag = 0x65566E54, kSemaphoreTag = 0x73506852,
                   kQueueTag = 0x6D536751, kFastMutexTag = 0x664D7458, kFastCondTag = 0x664E6456;

// ---------------------------------------------------------------- mutexes
// OSMutex and OSFastMutex: recursive; only the owner may unlock. (Cafe OS's
// mutexes also raise the owner's priority while a better thread waits: not
// modelled.) Spin locks are the same here, and wait without spinning.

struct Mutex {
    Thread* owner = nullptr;
    uint32_t count = 0;
    WaitQueue waiters;
};

std::unordered_map<uint32_t, Mutex> g_mutexes, g_fast_mutexes, g_spin_locks;

Mutex& mutex_at(rt::Cpu& c, std::unordered_map<uint32_t, Mutex>& map, uint32_t a, const char* function) {
    const auto it = map.find(a);
    if (it == map.end()) rt::fatal(&c, "%s on %08X, which was never initialised", function, a);
    return it->second;
}

void init_mutex(std::unordered_map<uint32_t, Mutex>& map, uint32_t a, uint32_t tag, uint32_t name) {
    auto lk = kernel::lock();
    Mutex& m = map[a];
    if (!m.waiters.empty()) rt::fatal(nullptr, "a mutex initialised again at %08X while threads wait on it", a);
    m = Mutex{};
    if (tag) {
        rt::poke32(a, tag);
        rt::poke32(a + 4, name);
    }
}

void lock_mutex(std::unique_lock<std::mutex>& lk, Mutex& m, uint32_t a, const char* what) {
    Thread* self = kernel::current();
    if (m.owner == self) {
        ++m.count;
        return;
    }
    while (m.owner) kernel::wait(lk, m.waiters, what, a);
    m.owner = self;
    m.count = 1;
}

bool try_lock_mutex(Mutex& m) {
    Thread* self = kernel::current();
    if (m.owner == self) {
        ++m.count;
        return true;
    }
    if (m.owner) return false;
    m.owner = self;
    m.count = 1;
    return true;
}

void unlock_mutex(rt::Cpu& c, Mutex& m, uint32_t a, const char* function) {
    if (m.owner != kernel::current()) rt::fatal(&c, "%s on %08X, which this thread doesn't hold", function, a);
    if (--m.count == 0) {
        m.owner = nullptr;
        kernel::wake_one(m.waiters);
    }
}

void OSInitMutex(rt::Cpu& c) { init_mutex(g_mutexes, c.r[3], kMutexTag, 0); }
void OSInitMutexEx(rt::Cpu& c) { init_mutex(g_mutexes, c.r[3], kMutexTag, c.r[4]); }
void OSLockMutex(rt::Cpu& c) {
    auto lk = kernel::lock();
    lock_mutex(lk, mutex_at(c, g_mutexes, c.r[3], "OSLockMutex"), c.r[3], "OSLockMutex");
}
void OSTryLockMutex(rt::Cpu& c) {
    auto lk = kernel::lock();
    c.r[3] = try_lock_mutex(mutex_at(c, g_mutexes, c.r[3], "OSTryLockMutex"));
}
void OSUnlockMutex(rt::Cpu& c) {
    auto lk = kernel::lock();
    unlock_mutex(c, mutex_at(c, g_mutexes, c.r[3], "OSUnlockMutex"), c.r[3], "OSUnlockMutex");
}

void OSFastMutex_Init(rt::Cpu& c) { init_mutex(g_fast_mutexes, c.r[3], kFastMutexTag, c.r[4]); }
void OSFastMutex_Lock(rt::Cpu& c) {
    auto lk = kernel::lock();
    lock_mutex(lk, mutex_at(c, g_fast_mutexes, c.r[3], "OSFastMutex_Lock"), c.r[3], "OSFastMutex_Lock");
}
void OSFastMutex_TryLock(rt::Cpu& c) {
    auto lk = kernel::lock();
    c.r[3] = try_lock_mutex(mutex_at(c, g_fast_mutexes, c.r[3], "OSFastMutex_TryLock"));
}
void OSFastMutex_Unlock(rt::Cpu& c) {
    auto lk = kernel::lock();
    unlock_mutex(c, mutex_at(c, g_fast_mutexes, c.r[3], "OSFastMutex_Unlock"), c.r[3], "OSFastMutex_Unlock");
}

// Spin locks. The uninterruptible kind also disables interrupts while held,
// as on the console; what they were is restored on release.
std::unordered_map<uint32_t, bool> g_spin_saved_interrupts;

void OSInitSpinLock(rt::Cpu& c) { init_mutex(g_spin_locks, c.r[3], 0, 0); }
void OSAcquireSpinLock(rt::Cpu& c) {
    auto lk = kernel::lock();
    lock_mutex(lk, mutex_at(c, g_spin_locks, c.r[3], "OSAcquireSpinLock"), c.r[3], "OSAcquireSpinLock");
    c.r[3] = 1;
}
void OSTryAcquireSpinLock(rt::Cpu& c) {
    auto lk = kernel::lock();
    c.r[3] = try_lock_mutex(mutex_at(c, g_spin_locks, c.r[3], "OSTryAcquireSpinLock"));
}
// BOOL OSTryAcquireSpinLockWithTimeout(OSSpinLock*, OSTime timeout in nanoseconds)
bool acquire_with_timeout(rt::Cpu& c, const char* function) {
    const uint32_t a = c.r[3];
    const int64_t ns = static_cast<int64_t>(uint64_t{c.r[5]} << 32 | c.r[6]);
    const auto deadline = kernel::Clock::now() + std::chrono::nanoseconds(ns > 0 ? ns : 0);
    auto lk = kernel::lock();
    Mutex& m = mutex_at(c, g_spin_locks, a, function);
    if (try_lock_mutex(m)) return true;
    while (m.owner)
        if (!kernel::wait(lk, m.waiters, function, a, deadline)) return false;
    return try_lock_mutex(m);
}
void OSTryAcquireSpinLockWithTimeout(rt::Cpu& c) { c.r[3] = acquire_with_timeout(c, "OSTryAcquireSpinLockWithTimeout"); }
void OSReleaseSpinLock(rt::Cpu& c) {
    auto lk = kernel::lock();
    unlock_mutex(c, mutex_at(c, g_spin_locks, c.r[3], "OSReleaseSpinLock"), c.r[3], "OSReleaseSpinLock");
    c.r[3] = 1;
}
void OSUninterruptibleSpinLock_Acquire(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    const bool before = kernel::disable_interrupts();
    OSAcquireSpinLock(c);
    auto lk = kernel::lock();
    if (g_spin_locks[a].count == 1) g_spin_saved_interrupts[a] = before;
}
void OSUninterruptibleSpinLock_TryAcquire(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    const bool before = kernel::disable_interrupts();
    OSTryAcquireSpinLock(c);
    auto lk = kernel::lock();
    if (!c.r[3]) {
        lk.unlock();
        kernel::restore_interrupts(before);
    } else if (g_spin_locks[a].count == 1) {
        g_spin_saved_interrupts[a] = before;
    }
}
void OSUninterruptibleSpinLock_TryAcquireWithTimeout(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    const bool before = kernel::disable_interrupts();
    c.r[3] = acquire_with_timeout(c, "OSUninterruptibleSpinLock_TryAcquireWithTimeout");
    auto lk = kernel::lock();
    if (!c.r[3]) {
        lk.unlock();
        kernel::restore_interrupts(before);
    } else if (g_spin_locks[a].count == 1) {
        g_spin_saved_interrupts[a] = before;
    }
}
void OSUninterruptibleSpinLock_Release(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    bool restore = false, enabled = false;
    {
        auto lk = kernel::lock();
        Mutex& m = mutex_at(c, g_spin_locks, a, "OSUninterruptibleSpinLock_Release");
        if (m.count == 1) {
            restore = true;
            enabled = g_spin_saved_interrupts[a];
        }
        unlock_mutex(c, m, a, "OSUninterruptibleSpinLock_Release");
    }
    if (restore) kernel::restore_interrupts(enabled);
    c.r[3] = 1;
}

// ---------------------------------------------------------------- conditions
// OSWaitCond releases the mutex (however many times it is held), waits, and
// takes it back as many times. OSSignalCond wakes every waiter.

std::unordered_map<uint32_t, WaitQueue> g_conds, g_fast_conds;

void init_cond(std::unordered_map<uint32_t, WaitQueue>& map, uint32_t a, uint32_t tag, uint32_t name) {
    auto lk = kernel::lock();
    WaitQueue& q = map[a];
    if (!q.empty()) rt::fatal(nullptr, "a condition variable initialised again at %08X while threads wait on it", a);
    rt::poke32(a, tag);
    rt::poke32(a + 4, name);
}

void wait_cond(rt::Cpu& c, std::unordered_map<uint32_t, WaitQueue>& conds, std::unordered_map<uint32_t, Mutex>& mutexes,
               const char* function) {
    const uint32_t ca = c.r[3], ma = c.r[4];
    auto lk = kernel::lock();
    const auto it = conds.find(ca);
    if (it == conds.end()) rt::fatal(&c, "%s on %08X, which was never initialised", function, ca);
    Mutex& m = mutex_at(c, mutexes, ma, function);
    if (m.owner != kernel::current()) rt::fatal(&c, "%s with mutex %08X, which this thread doesn't hold", function, ma);
    const uint32_t count = m.count;
    m.owner = nullptr;
    m.count = 0;
    kernel::wake_one(m.waiters);
    kernel::wait(lk, it->second, function, ca);
    lock_mutex(lk, m, ma, function);
    m.count = count;
}

void signal_cond(rt::Cpu& c, std::unordered_map<uint32_t, WaitQueue>& conds, const char* function) {
    auto lk = kernel::lock();
    const auto it = conds.find(c.r[3]);
    if (it == conds.end()) rt::fatal(&c, "%s on %08X, which was never initialised", function, c.r[3]);
    kernel::wake_all(it->second);
}

void OSInitCond(rt::Cpu& c) { init_cond(g_conds, c.r[3], kCondTag, 0); }
void OSInitCondEx(rt::Cpu& c) { init_cond(g_conds, c.r[3], kCondTag, c.r[4]); }
void OSWaitCond(rt::Cpu& c) { wait_cond(c, g_conds, g_mutexes, "OSWaitCond"); }
void OSSignalCond(rt::Cpu& c) { signal_cond(c, g_conds, "OSSignalCond"); }
void OSFastCond_Init(rt::Cpu& c) { init_cond(g_fast_conds, c.r[3], kFastCondTag, c.r[4]); }
void OSFastCond_Wait(rt::Cpu& c) { wait_cond(c, g_fast_conds, g_fast_mutexes, "OSFastCond_Wait"); }
void OSFastCond_Signal(rt::Cpu& c) { signal_cond(c, g_fast_conds, "OSFastCond_Signal"); }

// ---------------------------------------------------------------- events
// Manual events stay signalled until reset, and wake every waiter. An
// automatic event wakes one waiter and resets; with none waiting it stays
// signalled for the next. Its value is kept in the guest structure (0x0C).

struct Event {
    bool value = false;
    bool automatic = false;
    WaitQueue waiters;
};
std::unordered_map<uint32_t, Event> g_events;

Event& event_at(rt::Cpu& c, uint32_t a, const char* function) {
    const auto it = g_events.find(a);
    if (it == g_events.end()) rt::fatal(&c, "%s on %08X, which was never initialised", function, a);
    return it->second;
}
void set_value(uint32_t a, Event& e, bool v) {
    e.value = v;
    rt::poke32(a + 0x0C, v);
}

void init_event(rt::Cpu& c, uint32_t name) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Event& e = g_events[a];
    if (!e.waiters.empty()) rt::fatal(&c, "an event initialised again at %08X while threads wait on it", a);
    e.automatic = c.r[5] == 1;
    rt::poke32(a, kEventTag);
    rt::poke32(a + 4, name);
    rt::poke32(a + 0x20, c.r[5]);
    set_value(a, e, c.r[4] != 0);
}
void OSInitEvent(rt::Cpu& c) { init_event(c, 0); }
void OSInitEventEx(rt::Cpu& c) { init_event(c, c.r[6]); }

void OSSignalEvent(rt::Cpu& c) {
    auto lk = kernel::lock();
    Event& e = event_at(c, c.r[3], "OSSignalEvent");
    if (e.automatic) {
        if (!kernel::wake_one(e.waiters)) set_value(c.r[3], e, true);
    } else {
        set_value(c.r[3], e, true);
        kernel::wake_all(e.waiters);
    }
}
void OSSignalEventAll(rt::Cpu& c) {
    auto lk = kernel::lock();
    Event& e = event_at(c, c.r[3], "OSSignalEventAll");
    if (e.automatic) {
        if (!kernel::wake_all(e.waiters)) set_value(c.r[3], e, true);
    } else {
        set_value(c.r[3], e, true);
        kernel::wake_all(e.waiters);
    }
}
void OSResetEvent(rt::Cpu& c) {
    auto lk = kernel::lock();
    set_value(c.r[3], event_at(c, c.r[3], "OSResetEvent"), false);
}

// A woken waiter of an automatic event has it (the signal didn't set it); of
// a manual event, it is set.
bool wait_event(rt::Cpu& c, std::optional<kernel::Clock::time_point> deadline, const char* function) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Event& e = event_at(c, a, function);
    if (e.value) {
        if (e.automatic) set_value(a, e, false);
        return true;
    }
    return kernel::wait(lk, e.waiters, function, a, deadline);
}
void OSWaitEvent(rt::Cpu& c) { wait_event(c, std::nullopt, "OSWaitEvent"); }
// BOOL OSWaitEventWithTimeout(OSEvent*, OSTime timeout): the timeout taken as
// nanoseconds (unconfirmed; docs/runtime.md).
void OSWaitEventWithTimeout(rt::Cpu& c) {
    const int64_t ns = static_cast<int64_t>(uint64_t{c.r[5]} << 32 | c.r[6]);
    c.r[3] = wait_event(c, kernel::Clock::now() + std::chrono::nanoseconds(ns > 0 ? ns : 0), "OSWaitEventWithTimeout");
}

// ---------------------------------------------------------------- semaphores
// The count is kept in the guest structure (0x0C). Each call returns the
// count from before it.

struct Semaphore {
    int32_t count = 0;
    WaitQueue waiters;
};
std::unordered_map<uint32_t, Semaphore> g_semaphores;

Semaphore& semaphore_at(rt::Cpu& c, uint32_t a, const char* function) {
    const auto it = g_semaphores.find(a);
    if (it == g_semaphores.end()) rt::fatal(&c, "%s on %08X, which was never initialised", function, a);
    return it->second;
}
void set_count(uint32_t a, Semaphore& s, int32_t v) {
    s.count = v;
    rt::poke32(a + 0x0C, static_cast<uint32_t>(v));
}

void init_semaphore(rt::Cpu& c, uint32_t name) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Semaphore& s = g_semaphores[a];
    if (!s.waiters.empty()) rt::fatal(&c, "a semaphore initialised again at %08X while threads wait on it", a);
    rt::poke32(a, kSemaphoreTag);
    rt::poke32(a + 4, name);
    set_count(a, s, static_cast<int32_t>(c.r[4]));
}
void OSInitSemaphore(rt::Cpu& c) { init_semaphore(c, 0); }
void OSInitSemaphoreEx(rt::Cpu& c) { init_semaphore(c, c.r[5]); }

void OSWaitSemaphore(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Semaphore& s = semaphore_at(c, a, "OSWaitSemaphore");
    while (s.count <= 0) kernel::wait(lk, s.waiters, "OSWaitSemaphore", a);
    const int32_t before = s.count;
    set_count(a, s, before - 1);
    c.r[3] = static_cast<uint32_t>(before);
}
void OSTryWaitSemaphore(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Semaphore& s = semaphore_at(c, a, "OSTryWaitSemaphore");
    const int32_t before = s.count;
    if (before > 0) set_count(a, s, before - 1);
    c.r[3] = static_cast<uint32_t>(before);
}
void OSSignalSemaphore(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Semaphore& s = semaphore_at(c, a, "OSSignalSemaphore");
    const int32_t before = s.count;
    set_count(a, s, before + 1);
    kernel::wake_one(s.waiters);
    c.r[3] = static_cast<uint32_t>(before);
}
void OSGetSemaphoreCount(rt::Cpu& c) {
    auto lk = kernel::lock();
    c.r[3] = static_cast<uint32_t>(semaphore_at(c, c.r[3], "OSGetSemaphoreCount").count);
}

// ---------------------------------------------------------------- message queues
// The messages (16 bytes each) are kept in the guest's own array, and the
// queue's first index and count in its structure (0x34, 0x38), as on the
// console.

constexpr uint32_t kBlocking = 1, kHighPriority = 2;

// Each queue has a lock of its own: a send or receive with nobody waiting
// on the queue (the usual case) takes only that, not the scheduler's. One
// of the game's threads turns its message loop over millions of times a
// second while it waits for time to pass; on the scheduler's lock that held
// every other thread up. A thread that has to wait, or wake another, takes
// the scheduler's lock first, then the queue's; it counts itself in
// `waiters` (under the queue's lock) before it waits, so a send or receive
// that sees nobody waiting really has nobody to wake.
struct Queue {
    std::mutex m;
    uint32_t messages = 0, size = 0, first = 0, used = 0;
    uint32_t waiters = 0;  // threads waiting, or about to, on either side
    WaitQueue senders, receivers;
};
// The queues by address: an open-addressed table read without a lock (a
// queue is never freed, and is in the table before its address is), added
// to under the scheduler's.
constexpr size_t kQueueSlots = 8192;
struct QueueSlot {
    std::atomic<uint32_t> address{0};
    std::atomic<Queue*> queue{nullptr};
};
QueueSlot g_queue_table[kQueueSlots];
std::vector<std::unique_ptr<Queue>> g_queue_store;

Queue* find_queue(uint32_t a) {
    for (size_t i = (a >> 2) % kQueueSlots, n = 0; n < kQueueSlots; i = (i + 1) % kQueueSlots, ++n) {
        const uint32_t at = g_queue_table[i].address.load(std::memory_order_acquire);
        if (at == a) return g_queue_table[i].queue.load(std::memory_order_relaxed);
        if (at == 0) return nullptr;
    }
    return nullptr;
}
Queue* add_queue(uint32_t a) {  // under the scheduler's lock
    Queue* q = g_queue_store.emplace_back(std::make_unique<Queue>()).get();
    for (size_t i = (a >> 2) % kQueueSlots, n = 0; n < kQueueSlots; i = (i + 1) % kQueueSlots, ++n) {
        if (g_queue_table[i].address.load(std::memory_order_relaxed) != 0) continue;
        g_queue_table[i].queue.store(q, std::memory_order_relaxed);
        g_queue_table[i].address.store(a, std::memory_order_release);
        return q;
    }
    rt::fatal(nullptr, "more than %zu message queues", kQueueSlots);
}
Queue& queue_at(rt::Cpu& c, uint32_t a, const char* function) {
    Queue* q = find_queue(a);
    if (!q) rt::fatal(&c, "%s on %08X, which was never initialised", function, a);
    return *q;
}
void put_indices(uint32_t a, const Queue& q) {
    rt::poke32(a + 0x34, q.first);
    rt::poke32(a + 0x38, q.used);
}

void init_queue(rt::Cpu& c, uint32_t name) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Queue* q = find_queue(a);
    if (!q) q = add_queue(a);
    const std::lock_guard qg(q->m);
    if (q->waiters || !q->senders.empty() || !q->receivers.empty())
        rt::fatal(&c, "a message queue initialised again at %08X while threads wait on it", a);
    q->messages = c.r[4];
    q->size = c.r[5];
    q->first = q->used = 0;
    if (q->size && !rt::mapped(q->messages, q->size * 16))
        rt::fatal(&c, "a message queue at %08X whose %u messages at %08X aren't memory", a, q->size, q->messages);
    rt::poke32(a, kQueueTag);
    rt::poke32(a + 4, name);
    rt::poke32(a + 0x2C, q->messages);
    rt::poke32(a + 0x30, q->size);
    put_indices(a, *q);
}
void OSInitMessageQueue(rt::Cpu& c) { init_queue(c, 0); }
void OSInitMessageQueueEx(rt::Cpu& c) { init_queue(c, c.r[6]); }

// A message in (under the queue's lock, with room).
void put_message(uint32_t a, Queue& q, uint32_t message, bool first) {
    uint32_t slot;
    if (first) {
        q.first = (q.first + q.size - 1) % q.size;
        slot = q.first;
    } else {
        slot = (q.first + q.used) % q.size;
    }
    std::memcpy(rt::guest_ptr(q.messages + slot * 16), rt::guest_ptr(message), 16);
    ++q.used;
    put_indices(a, q);
}
// The first message out, or only looked at (under the queue's lock, with one).
void take_message(uint32_t a, Queue& q, uint32_t message, bool peek) {
    std::memcpy(rt::guest_ptr(message), rt::guest_ptr(q.messages + q.first * 16), 16);
    if (peek) return;
    q.first = (q.first + 1) % q.size;
    --q.used;
    put_indices(a, q);
}

bool send(rt::Cpu& c, bool jam, const char* function) {
    const uint32_t a = c.r[3], message = c.r[4], flags = c.r[5];
    const bool first = jam || (flags & kHighPriority);
    Queue& q = queue_at(c, a, function);
    {  // nobody waiting: the queue's lock alone
        const std::lock_guard qg(q.m);
        if (!q.waiters) {
            if (q.used < q.size) {
                put_message(a, q, message, first);
                return true;
            }
            if (!(flags & kBlocking)) return false;
        }
    }
    auto lk = kernel::lock();
    std::unique_lock ql(q.m);
    while (q.used == q.size) {
        if (!(flags & kBlocking)) return false;
        ++q.waiters;
        ql.unlock();
        kernel::wait(lk, q.senders, function, a);
        ql.lock();
        --q.waiters;
    }
    put_message(a, q, message, first);
    kernel::wake_one(q.receivers);
    return true;
}
void OSSendMessage(rt::Cpu& c) { c.r[3] = send(c, false, "OSSendMessage"); }
void OSJamMessage(rt::Cpu& c) { c.r[3] = send(c, true, "OSJamMessage"); }

bool receive(rt::Cpu& c, bool peek, const char* function) {
    const uint32_t a = c.r[3], message = c.r[4], flags = c.r[5];
    Queue& q = queue_at(c, a, function);
    {  // nobody waiting: the queue's lock alone
        const std::lock_guard qg(q.m);
        if (!q.waiters) {
            if (q.used) {
                take_message(a, q, message, peek);
                return true;
            }
            if (peek || !(flags & kBlocking)) return false;
        }
    }
    auto lk = kernel::lock();
    std::unique_lock ql(q.m);
    while (q.used == 0) {
        if (peek || !(flags & kBlocking)) return false;
        ++q.waiters;
        ql.unlock();
        kernel::wait(lk, q.receivers, function, a);
        ql.lock();
        --q.waiters;
    }
    take_message(a, q, message, peek);
    if (!peek) kernel::wake_one(q.senders);
    return true;
}
void OSReceiveMessage(rt::Cpu& c) { c.r[3] = receive(c, false, "OSReceiveMessage"); }
void OSPeekMessage(rt::Cpu& c) { c.r[3] = receive(c, true, "OSPeekMessage"); }

}  // namespace

bool post_message(uint32_t a, uint32_t message) {
    auto lk = kernel::lock();
    Queue* q = find_queue(a);
    if (!q) rt::fatal(nullptr, "a message posted to %08X, which was never initialised as a queue", a);
    const std::lock_guard qg(q->m);
    if (q->used == q->size) return false;
    put_message(a, *q, message, false);
    kernel::wake_one(q->receivers);
    return true;
}

namespace {

const rt::NativeEntry kSync[] = {
    {"coreinit", "OSInitMutex", OSInitMutex},
    {"coreinit", "OSInitMutexEx", OSInitMutexEx},
    {"coreinit", "OSLockMutex", OSLockMutex},
    {"coreinit", "OSTryLockMutex", OSTryLockMutex},
    {"coreinit", "OSUnlockMutex", OSUnlockMutex},
    {"coreinit", "OSFastMutex_Init", OSFastMutex_Init},
    {"coreinit", "OSFastMutex_Lock", OSFastMutex_Lock},
    {"coreinit", "OSFastMutex_TryLock", OSFastMutex_TryLock},
    {"coreinit", "OSFastMutex_Unlock", OSFastMutex_Unlock},
    {"coreinit", "OSInitSpinLock", OSInitSpinLock},
    {"coreinit", "OSAcquireSpinLock", OSAcquireSpinLock},
    {"coreinit", "OSTryAcquireSpinLock", OSTryAcquireSpinLock},
    {"coreinit", "OSTryAcquireSpinLockWithTimeout", OSTryAcquireSpinLockWithTimeout},
    {"coreinit", "OSReleaseSpinLock", OSReleaseSpinLock},
    {"coreinit", "OSUninterruptibleSpinLock_Acquire", OSUninterruptibleSpinLock_Acquire},
    {"coreinit", "OSUninterruptibleSpinLock_TryAcquire", OSUninterruptibleSpinLock_TryAcquire},
    {"coreinit", "OSUninterruptibleSpinLock_TryAcquireWithTimeout", OSUninterruptibleSpinLock_TryAcquireWithTimeout},
    {"coreinit", "OSUninterruptibleSpinLock_Release", OSUninterruptibleSpinLock_Release},
    {"coreinit", "OSInitCond", OSInitCond},
    {"coreinit", "OSInitCondEx", OSInitCondEx},
    {"coreinit", "OSWaitCond", OSWaitCond},
    {"coreinit", "OSSignalCond", OSSignalCond},
    {"coreinit", "OSFastCond_Init", OSFastCond_Init},
    {"coreinit", "OSFastCond_Wait", OSFastCond_Wait},
    {"coreinit", "OSFastCond_Signal", OSFastCond_Signal},
    {"coreinit", "OSInitEvent", OSInitEvent},
    {"coreinit", "OSInitEventEx", OSInitEventEx},
    {"coreinit", "OSSignalEvent", OSSignalEvent},
    {"coreinit", "OSSignalEventAll", OSSignalEventAll},
    {"coreinit", "OSResetEvent", OSResetEvent},
    {"coreinit", "OSWaitEvent", OSWaitEvent},
    {"coreinit", "OSWaitEventWithTimeout", OSWaitEventWithTimeout},
    {"coreinit", "OSInitSemaphore", OSInitSemaphore},
    {"coreinit", "OSInitSemaphoreEx", OSInitSemaphoreEx},
    {"coreinit", "OSWaitSemaphore", OSWaitSemaphore},
    {"coreinit", "OSTryWaitSemaphore", OSTryWaitSemaphore},
    {"coreinit", "OSSignalSemaphore", OSSignalSemaphore},
    {"coreinit", "OSGetSemaphoreCount", OSGetSemaphoreCount},
    {"coreinit", "OSInitMessageQueue", OSInitMessageQueue},
    {"coreinit", "OSInitMessageQueueEx", OSInitMessageQueueEx},
    {"coreinit", "OSSendMessage", OSSendMessage},
    {"coreinit", "OSJamMessage", OSJamMessage},
    {"coreinit", "OSReceiveMessage", OSReceiveMessage},
    {"coreinit", "OSPeekMessage", OSPeekMessage},
};

}  // namespace

void provide_sync() { rt::provide(kSync); }

}  // namespace windwaker
