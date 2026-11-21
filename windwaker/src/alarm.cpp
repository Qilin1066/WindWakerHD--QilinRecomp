// coreinit's alarms: a callback after a delay, once or periodically.
//
// On the console an alarm's callback runs as an interrupt on the core that
// set it, ahead of whatever thread runs there. Here a host timer thread
// watches the deadlines, and each core has a handler thread of the runtime's
// own, at a priority above any a program can give: a firing alarm makes it
// ready, and it runs the callback at that core's next switch point
// (kernel.hpp), or at once if the core is idle. The callback is called as
// callback(alarm, context), the context being an OSContext of the runtime's.
//
// The alarm's fields a program might read directly are kept in its structure:
// the tag, the callback, the next firing time, the period and the user data.
#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "cafe.hpp"
#include "kernel.hpp"
#include "qilin/rt/system.hpp"

namespace windwaker {

using namespace qilin;
using kernel::Clock;

namespace {

constexpr uint32_t kAlarmTag = 0x614C724D;  // 'aLrM'
constexpr uint32_t kAlarmSize = 0x58;
namespace field {
constexpr uint32_t tag = 0x00, name = 0x04, callback = 0x0C, group = 0x10, next_fire = 0x18, period = 0x28,
                   start = 0x30, user_data = 0x38, state = 0x3C;
}

struct Alarm {
    uint32_t callback = 0;
    uint64_t period = 0;      // ticks; 0: once
    Clock::time_point due;    // the next firing
    bool set = false;
    uint64_t generation = 0;  // a firing scheduled for an older generation is stale
    int core = kernel::kMainCore;
    uint32_t group = 0;
    kernel::WaitQueue waiters;
    bool fired = false;  // since last set (OSWaitAlarm)
};

std::unordered_map<uint32_t, Alarm> g_alarms;

struct Firing {
    uint32_t alarm;
    uint64_t generation;
};

// The timer thread's schedule, and each core's handler's work, under the scheduler's lock.
std::multimap<Clock::time_point, Firing> g_schedule;
std::condition_variable g_timer_cv;
std::deque<Firing> g_work[kernel::kCores];
kernel::WaitQueue g_handler_wait[kernel::kCores];
uint32_t g_context = 0;  // an OSContext for the callbacks
std::once_flag g_started;

uint64_t now_ticks() { return calendar_ticks(); }  // OSGetTime's clock

Clock::duration duration_of(uint64_t ticks) {
    return std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds(static_cast<int64_t>(static_cast<double>(ticks) * 1e9 / kTimerHz)));
}

void put64(uint32_t a, uint64_t v) {
    rt::poke32(a, static_cast<uint32_t>(v >> 32));
    rt::poke32(a + 4, static_cast<uint32_t>(v));
}

// Schedules the alarm's next firing, at alarm.due (the scheduler's lock held).
void schedule(uint32_t a, Alarm& alarm) {
    g_schedule.emplace(alarm.due, Firing{a, alarm.generation});
    const auto ahead = std::chrono::duration_cast<std::chrono::nanoseconds>(alarm.due - Clock::now()).count();
    put64(a + field::next_fire, now_ticks() + static_cast<uint64_t>(std::max<int64_t>(0, ahead)) * kTimerHz / 1'000'000'000);
    g_timer_cv.notify_one();
}

void cancel(uint32_t a, Alarm& alarm) {
    if (alarm.set) kernel::expect_external(-1);
    alarm.set = false;
    ++alarm.generation;
    rt::poke32(a + field::state, 0);
    kernel::wake_all(alarm.waiters);
}

void timer_main() {
    auto lk = kernel::lock();
    for (;;) {
        if (g_schedule.empty()) {
            g_timer_cv.wait(lk);
            continue;
        }
        const auto next = g_schedule.begin()->first;
        if (Clock::now() < next) {
            g_timer_cv.wait_until(lk, next);
            continue;
        }
        const Firing f = g_schedule.begin()->second;
        g_schedule.erase(g_schedule.begin());
        const auto it = g_alarms.find(f.alarm);
        if (it == g_alarms.end() || !it->second.set || it->second.generation != f.generation) continue;
        g_work[it->second.core].push_back(f);
        kernel::wake_one(g_handler_wait[it->second.core]);
    }
}

void handler_main(rt::Cpu& c, void* arg) {
    const int core = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    auto lk = kernel::lock();
    for (;;) {
        while (g_work[core].empty()) kernel::wait(lk, g_handler_wait[core], "alarms", 0);
        const Firing f = g_work[core].front();
        g_work[core].pop_front();
        const auto it = g_alarms.find(f.alarm);
        if (it == g_alarms.end() || !it->second.set || it->second.generation != f.generation) continue;
        Alarm& alarm = it->second;
        const uint32_t callback = alarm.callback;
        if (alarm.period) {
            // From when it was due, not from now, so a periodic alarm doesn't
            // drift; periods missed altogether (the host was too slow) are skipped.
            const Clock::duration period = duration_of(alarm.period);
            const auto now = Clock::now();
            do alarm.due += period;
            while (alarm.due <= now);
            schedule(f.alarm, alarm);
        } else {
            alarm.set = false;
            kernel::expect_external(-1);
            rt::poke32(f.alarm + field::state, 0);
        }
        alarm.fired = true;
        kernel::wake_all(alarm.waiters);
        lk.unlock();
        if (callback) {
            c.r[3] = f.alarm;
            c.r[4] = g_context;
            c.lr = 0;
            rt::call(c, callback);
        }
        lk.lock();
    }
}

void start_threads() {
    g_context = kernel::system_alloc(0x320, 8);
    rt::poke32(g_context, 0x4F53436F);  // "OSContxt"
    rt::poke32(g_context + 4, 0x6E747874);
    std::thread(timer_main).detach();
    static const char* const names[] = {"alarms on core 0", "alarms on core 1", "alarms on core 2"};
    for (int core = 0; core < kernel::kCores; ++core)
        kernel::create_system_thread(names[core], -1, 1u << core, handler_main, reinterpret_cast<void*>(intptr_t{core}),
                                     64 * 1024);
}

Alarm& alarm_at(rt::Cpu& c, uint32_t a, const char* function) {
    const auto it = g_alarms.find(a);
    if (it == g_alarms.end()) rt::fatal(&c, "%s on %08X, which OSCreateAlarm never made", function, a);
    return it->second;
}

void create(rt::Cpu& c, uint32_t name) {
    const uint32_t a = c.r[3];
    if (!rt::mapped(a, kAlarmSize)) rt::fatal(&c, "OSCreateAlarm: %08X isn't memory", a);
    auto lk = kernel::lock();
    Alarm& alarm = g_alarms[a];
    if (alarm.set) cancel(a, alarm);
    if (!alarm.waiters.empty()) rt::fatal(&c, "an alarm made again at %08X while threads wait on it", a);
    alarm = Alarm{};
    std::memset(rt::guest_ptr(a), 0, kAlarmSize);
    rt::poke32(a + field::tag, kAlarmTag);
    rt::poke32(a + field::name, name);
}
void OSCreateAlarm(rt::Cpu& c) { create(c, 0); }
void OSCreateAlarmEx(rt::Cpu& c) { create(c, c.r[4]); }

void set(rt::Cpu& c, uint32_t a, uint64_t first, uint64_t period, uint32_t callback, const char* function) {
    std::call_once(g_started, start_threads);
    auto lk = kernel::lock();
    Alarm& alarm = alarm_at(c, a, function);
    if (alarm.set) cancel(a, alarm);
    alarm.callback = callback;
    alarm.period = period;
    alarm.set = true;
    alarm.fired = false;
    alarm.core = kernel::core_of(kernel::current());
    kernel::expect_external(1);
    rt::poke32(a + field::callback, callback);
    put64(a + field::period, period);
    put64(a + field::start, now_ticks() + first);
    rt::poke32(a + field::state, 1);
    alarm.due = Clock::now() + duration_of(first);
    schedule(a, alarm);
}

// BOOL OSSetAlarm(OSAlarm*, OSTime delay, OSAlarmCallback): the delay in r5:r6.
void OSSetAlarm(rt::Cpu& c) {
    set(c, c.r[3], uint64_t{c.r[5]} << 32 | c.r[6], 0, c.r[7], "OSSetAlarm");
    c.r[3] = 1;
}
// BOOL OSSetPeriodicAlarm(OSAlarm*, OSTime start, OSTime period, OSAlarmCallback)
void OSSetPeriodicAlarm(rt::Cpu& c) {
    const uint64_t period = uint64_t{c.r[7]} << 32 | c.r[8];
    if (period == 0) rt::fatal(&c, "OSSetPeriodicAlarm with a period of 0");
    set(c, c.r[3], uint64_t{c.r[5]} << 32 | c.r[6], period, c.r[9], "OSSetPeriodicAlarm");
    c.r[3] = 1;
}

// BOOL OSCancelAlarm(OSAlarm*): whether it was set.
void OSCancelAlarm(rt::Cpu& c) {
    auto lk = kernel::lock();
    Alarm& alarm = alarm_at(c, c.r[3], "OSCancelAlarm");
    const bool was = alarm.set;
    cancel(c.r[3], alarm);
    c.r[3] = was;
}

// void OSCancelAlarms(uint32_t group): every alarm of that group (OSSetAlarmTag).
void OSCancelAlarms(rt::Cpu& c) {
    auto lk = kernel::lock();
    for (auto& [a, alarm] : g_alarms)
        if (alarm.group == c.r[3] && alarm.set) cancel(a, alarm);
}

void OSSetAlarmTag(rt::Cpu& c) {
    auto lk = kernel::lock();
    alarm_at(c, c.r[3], "OSSetAlarmTag").group = c.r[4];
    rt::poke32(c.r[3] + field::group, c.r[4]);
}

void OSSetAlarmUserData(rt::Cpu& c) { rt::poke32(c.r[3] + field::user_data, c.r[4]); }
void OSGetAlarmUserData(rt::Cpu& c) { c.r[3] = rt::peek32(c.r[3] + field::user_data); }

// BOOL OSWaitAlarm(OSAlarm*): TRUE when it fires, FALSE if it's cancelled first (or isn't set).
void OSWaitAlarm(rt::Cpu& c) {
    const uint32_t a = c.r[3];
    auto lk = kernel::lock();
    Alarm& alarm = alarm_at(c, a, "OSWaitAlarm");
    if (!alarm.set) {
        c.r[3] = 0;
        return;
    }
    alarm.fired = false;
    kernel::wait(lk, alarm.waiters, "OSWaitAlarm", a);
    c.r[3] = alarm.fired;
}

const rt::NativeEntry kAlarms[] = {
    {"coreinit", "OSCreateAlarm", OSCreateAlarm},
    {"coreinit", "OSCreateAlarmEx", OSCreateAlarmEx},
    {"coreinit", "OSSetAlarm", OSSetAlarm},
    {"coreinit", "OSSetPeriodicAlarm", OSSetPeriodicAlarm},
    {"coreinit", "OSCancelAlarm", OSCancelAlarm},
    {"coreinit", "OSCancelAlarms", OSCancelAlarms},
    {"coreinit", "OSSetAlarmTag", OSSetAlarmTag},
    {"coreinit", "OSSetAlarmUserData", OSSetAlarmUserData},
    {"coreinit", "OSGetAlarmUserData", OSGetAlarmUserData},
    {"coreinit", "OSWaitAlarm", OSWaitAlarm},
};

}  // namespace

void provide_alarms() { rt::provide(kAlarms); }

}  // namespace windwaker
