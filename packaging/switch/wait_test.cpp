// Compiled by wait_test.py against the prepared console runtime.
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <latch>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
#define __SWITCH__ 1
#define REX_PLATFORM_LINUX 0
#define REX_SYS_COUNT(...) ((void)0)
#define REXCVAR_GET(name) 1
#define assert_true(value) assert(value)
enum class WaitResult { kFailed, kSuccess, kTimeout, kUserCallback };
struct Event {};
struct Semaphore {};
#include "conditions.inc"

struct WaitHandle {
    PosixConditionBase& object;
    PosixConditionBase& condition() { return object; }
};
using PosixWaitHandle = WaitHandle;
thread_local bool alertable_state_ = false;
struct Thread {
    static void GetCurrentThread();
};
template <> struct PosixCondition<Thread> {
    std::atomic<bool> pending{false};
    PosixConditionBase* callback_target = nullptr;
    const std::atomic<bool>* pending_user_callbacks_flag() { return &pending; }
    void SetWakeTarget(PosixConditionBase*, WakePoint*) {}
    bool DispatchQueuedUserCallbacks() {
        if (!pending.exchange(false)) return false;
        assert(callback_target->Wait(0ms) == WaitResult::kSuccess);
        return true;
    }
};
#include "waits.inc"
void Thread::GetCurrentThread() {
    static thread_local PosixCondition<Thread> thread;
    current_thread_condition_ = &thread;
}

// Model a worker getting descheduled just after it announced readiness.
struct Ready : PosixCondition<Event> {
    std::latch visible{1}, resume{1};
    Ready() : PosixCondition<Event>(false, false) {}
    bool Signal() override {
        const bool result = PosixCondition<Event>::Signal();
        visible.count_down();
        resume.wait();
        return result;
    }
};

static void WorkerBatch(bool alertable) {
    PosixCondition<Semaphore> jobs(0, 4);
    WaitHandle work{jobs};
    std::array<Ready, 4> events;
    std::array<std::thread, 4> workers;
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::thread([&, i] {
            WaitHandle event{events[i]};
            assert(SignalAndWait(&event, &work, alertable, 100ms) == WaitResult::kSuccess);
            if (i == 0) {
                // Complete the first job and wait again before the other workers run.
                PosixCondition<Event> done(false, false);
                WaitHandle next{done};
                assert(SignalAndWait(&next, &work, alertable, 4ms) == WaitResult::kTimeout);
            }
        });
        events[i].visible.wait();
        assert(events[i].Wait(0ms) == WaitResult::kSuccess);
    }
    assert(jobs.Release(4, nullptr));
    for (size_t i = 0; i < workers.size(); ++i) {
        events[i].resume.count_down();
        workers[i].join();
    }
    assert(jobs.Wait(0ms) == WaitResult::kTimeout);
}

static void RepeatedBatches() {
    constexpr auto forever = std::chrono::milliseconds::max();
    constexpr int rounds = 1000;
    PosixCondition<Semaphore> jobs(0, 4);
    WaitHandle work{jobs};
    PosixCondition<Event> events[] = {{false, false}, {false, false}, {false, false}, {false, false}};
    WaitHandle a{events[0]}, b{events[1]}, c{events[2]}, d{events[3]};
    WaitHandle* ready[] = {&a, &b, &c, &d};
    std::array<std::thread, 4> workers;
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::thread([&, i] {
            for (int n = 0; n < rounds; ++n) {
                assert(SignalAndWait(ready[i], &work, i % 2, forever) == WaitResult::kSuccess);
            }
        });
    }
    for (int n = 0; n < rounds; ++n) {
        assert(WaitMultiple(ready, 4, true, false, 2s).first == WaitResult::kSuccess);
        assert(jobs.Release(4, nullptr));
    }
    for (auto& worker : workers) worker.join();
    assert(jobs.Wait(0ms) == WaitResult::kTimeout);
}

static void CancellationAndPolling() {
    PosixCondition<Semaphore> jobs(0, 2), full(1, 1);
    PosixCondition<Event> done(false, false);
    WaitHandle work{jobs}, signal{done}, invalid{full};
    WaitHandle* handles[] = {&work, &signal};
    assert(Wait(&work, false, 2ms) == WaitResult::kTimeout);
    assert(SignalAndWait(&signal, &work, true, 0ms) == WaitResult::kTimeout);
    assert(done.Wait(0ms) == WaitResult::kSuccess);
    assert(jobs.Signal());
    assert(SignalAndWait(&invalid, &work, false, 0ms) == WaitResult::kFailed);
    assert(WaitMultiple(handles, 1, false, true, 0ms).first == WaitResult::kSuccess);

    // A poll can consume a spare permit, but must leave the reserved one alone.
    PosixConditionBase::Ticket ticket;
    jobs.Reserve(ticket);
    assert(jobs.Release(2, nullptr));
    assert(WaitMultiple(handles, 2, false, false, 0ms).first == WaitResult::kSuccess);
    assert(WaitMultiple(handles, 2, false, false, 0ms).first == WaitResult::kTimeout);
    assert(Wait(&work, false, 0ms) == WaitResult::kTimeout);
    ticket.Cancel();
    // A callback that waits on this same semaphore must not get stuck behind itself.
    Thread::GetCurrentThread();
    current_thread_condition_->callback_target = &jobs;
    current_thread_condition_->pending = true;
    assert(SignalAndWait(&signal, &work, true, 100ms) == WaitResult::kUserCallback);
    assert(Wait(&work, false, 0ms) == WaitResult::kTimeout);
}

int main() {
    for (int round = 0; round < 40; ++round) WorkerBatch(round % 2 == 1);
    RepeatedBatches();
    CancellationAndPolling();
    std::puts("PASS Switch semaphore handoff (40 fixed, 1000 concurrent), polling, cancellation and callbacks");
}
