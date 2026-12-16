/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "xcollie.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
#include "fault_log_file_return.h"
#include "fault_log_file_writer.h"
#include "hicollie_lite_log.h"
#include "small_diagnostics.h"
#endif

#ifndef SMALL_DIAGNOSTICS_HICOLLIE_TIMER_CAPACITY
#define SMALL_DIAGNOSTICS_HICOLLIE_TIMER_CAPACITY 128
#endif

namespace OHOS {
namespace HiviewDFX {
namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t TIMER_CAPACITY = SMALL_DIAGNOSTICS_HICOLLIE_TIMER_CAPACITY;
constexpr size_t RUNTIME_CELL_COUNT = 2;
static_assert(TIMER_CAPACITY > 0 && TIMER_CAPACITY < INT_MAX, "Timer pool capacity must be bounded");

struct TimerSlot {
    bool active = false;
    bool busy = false;
    int id = 0;
    Clock::time_point deadline{};
    XCollieCallback callback;
    void *arg = nullptr;
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
    Lite::SysFreezeTimeout timeout;
    TimerSlot *next = nullptr;
#endif
};

struct TimerRuntime;
void WorkerLoop(TimerRuntime *rt);

struct TimerRuntime {
    std::mutex mutex;
    std::condition_variable cv;
    pthread_t worker{};
    bool started = false;
    bool stopping = false;
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
    // Reuse the claimed slots as a FIFO. No extra task pool, no I/O on the timer thread.
    std::condition_variable reportsReady;
    pthread_t reporter{};
    bool reporting = false;
    TimerSlot *head = nullptr;
    TimerSlot *tail = nullptr;
#endif
    std::atomic<pid_t> ownerPid{0};
    std::array<TimerSlot, TIMER_CAPACITY> slots{};

    ~TimerRuntime()
    {
        if (ownerPid.load(std::memory_order_acquire) != getpid()) {
            return;
        }
        bool joinWorker = false;
        pthread_t target{};
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!started) {
                return;
            }
            stopping = true;
            cv.notify_all();
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
            reportsReady.notify_all();
#endif
            target = worker;
            started = false;
            if (!pthread_equal(target, pthread_self())) {
                joinWorker = true;
            } else {
                pthread_detach(target);
            }
        }
        if (joinWorker) {
            pthread_join(target, nullptr);
        }
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
        if (reporting) {
            pthread_join(reporter, nullptr);
        }
#endif
    }
};

void *WorkerEntry(void *arg)
{
    WorkerLoop(static_cast<TimerRuntime *>(arg));
    return nullptr;
}

struct RuntimeCell {
    RuntimeCell() : rt() {}
    ~RuntimeCell()
    {
        const pid_t owner = rt.ownerPid.load(std::memory_order_acquire);
        if (owner == 0 || owner == getpid()) {
            rt.~TimerRuntime();
        }
    }
    union {
        TimerRuntime rt;
    };
};

std::array<RuntimeCell, RUNTIME_CELL_COUNT> &RuntimeCells()
{
    static std::array<RuntimeCell, RUNTIME_CELL_COUNT> cells{};
    return cells;
}

TimerRuntime *Runtime()
{
    auto &cells = RuntimeCells();
    const pid_t pid = getpid();
    for (auto &cell : cells) {
        if (cell.rt.ownerPid.load(std::memory_order_acquire) == pid) {
            return &cell.rt;
        }
    }
    for (auto &cell : cells) {
        pid_t expected = 0;
        if (cell.rt.ownerPid.compare_exchange_strong(expected, pid, std::memory_order_acq_rel) ||
            expected == pid) {
            return &cell.rt;
        }
    }
    // Never acquire a lock inherited from a different process.
    return nullptr;
}

void ClearSlotLocked(TimerSlot &slot)
{
    slot.active = false;
    slot.busy = true;
    slot.id = 0;
    slot.deadline = {};
    slot.arg = nullptr;
}

int AllocateIdLocked(TimerRuntime &rt)
{
    // Inherit the ID cursor but not live slots across fork. Only one runtime per process owns it.
    static int nextId = 1;
    for (size_t tries = 0; tries <= TIMER_CAPACITY; ++tries) {
        const int candidate = nextId;
        nextId = (nextId == INT_MAX) ? 1 : (nextId + 1);
        const bool inUse = std::any_of(rt.slots.begin(), rt.slots.end(),
            [candidate](const TimerSlot &slot) { return slot.active && slot.id == candidate; });
        if (!inUse) {
            return candidate;
        }
    }
    return 0;
}

TimerSlot *FindFreeSlot(TimerRuntime &rt)
{
    const auto freeSlot = std::find_if(rt.slots.begin(), rt.slots.end(),
        [](const TimerSlot &slot) { return !slot.active && !slot.busy; });
    return freeSlot == rt.slots.end() ? nullptr : &(*freeSlot);
}

bool EnsureWorker(TimerRuntime &rt)
{
    if (rt.started) {
        return true;
    }
    if (pthread_create(&rt.worker, nullptr, WorkerEntry, &rt) != 0) {
        return false;
    }
    rt.started = true;
    return true;
}

bool WaitForDueSlot(TimerRuntime *rt, TimerSlot *&taken, void *&firedArg)
{
    std::unique_lock<std::mutex> lock(rt->mutex);
    while (!rt->stopping) {
        const auto now = Clock::now();
        auto earliest = Clock::time_point::max();
        TimerSlot *due = nullptr;
        void *dueArg = nullptr;
        for (auto &slot : rt->slots) {
            if (!slot.active) {
                continue;
            }
            if (slot.deadline <= now) {
                dueArg = slot.arg;
                ClearSlotLocked(slot);
                due = &slot;
                break;
            }
            earliest = std::min(earliest, slot.deadline);
        }
        if (due != nullptr) {
            taken = due;
            firedArg = dueArg;
            return true;
        }
        if (earliest == Clock::time_point::max()) {
            rt->cv.wait(lock);
        } else {
            rt->cv.wait_until(lock, earliest);
        }
    }
    return false;
}

#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
void *ReportLoop(void *arg)
{
    auto *rt = static_cast<TimerRuntime *>(arg);
    for (;;) {
        Lite::SysFreezeTimeout timeout;
        {
            std::unique_lock<std::mutex> lock(rt->mutex);
            rt->reportsReady.wait(lock, [rt] { return rt->stopping || rt->head != nullptr; });
            if (rt->head == nullptr) {
                return nullptr;
            }
            auto *slot = rt->head;
            rt->head = slot->next;
            if (rt->head == nullptr) {
                rt->tail = nullptr;
            }
            slot->next = nullptr;
            timeout = std::move(slot->timeout);
            slot->busy = false;
        }
        Lite::WriteSysFreeze(timeout);
    }
}

bool QueueTimeoutLocked(TimerRuntime &rt, TimerSlot &slot)
{
    if (!rt.reporting) {
        if (pthread_create(&rt.reporter, nullptr, ReportLoop, &rt) != 0) {
            slot.busy = false;
            return false;
        }
        rt.reporting = true;
    }
    if (rt.tail != nullptr) {
        rt.tail->next = &slot;
    } else {
        rt.head = &slot;
    }
    rt.tail = &slot;
    rt.reportsReady.notify_one();
    return true;
}
#endif

void FireSlot(TimerRuntime *rt, TimerSlot *taken, void *firedArg)
{
    XCollieCallback firedCb = std::move(taken->callback);
    taken->callback = nullptr;
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
    bool reportFailed = false;
    const bool log = taken->timeout.seconds != 0;
    if (log) {
        taken->timeout.observedNs = SmallDiagnostics::ClockNs(CLOCK_MONOTONIC);
        taken->timeout.realtimeNs = SmallDiagnostics::ClockNs(CLOCK_REALTIME);
    }
#endif
    {
        std::lock_guard<std::mutex> lock(rt->mutex);
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
        if (log && !rt->stopping) {
            reportFailed = !QueueTimeoutLocked(*rt, *taken);
        } else
#endif
        {
            taken->busy = false;
        }
    }
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
    if (reportFailed) {
        HicollieLiteLogInfo("SYS_FREEZE %{public}s", "report worker unavailable");
    }
#endif
    if (firedCb) {
        firedCb(firedArg);
    }
}

void WorkerLoop(TimerRuntime *rt)
{
    TimerSlot *taken = nullptr;
    void *firedArg = nullptr;
    while (WaitForDueSlot(rt, taken, firedArg)) {
        FireSlot(rt, taken, firedArg);
    }
}
} // namespace

XCollie::XCollie()
{
    // Clients can cancel during static teardown. Construct storage before
    // those clients, but claim a PID and start a worker only on first use.
    (void)RuntimeCells();
}

XCollie::~XCollie() = default;

int XCollie::SetTimer(const std::string &name, unsigned int timeout, XCollieCallback func, void *arg, unsigned int flag)
{
    bool supported = flag == XCOLLIE_FLAG_NOOP;
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
    if (flag == XCOLLIE_FLAG_LOG) {
        const uid_t uid = getuid();
        supported = IsSysFreezeService(uid) && geteuid() == uid;
    }
#endif
    if (!supported || name.empty() || timeout == 0) {
        return INVALID_ID;
    }
    const auto now = Clock::now();
    const auto timeoutSec = std::chrono::seconds(timeout);
    if (timeoutSec > std::chrono::duration_cast<std::chrono::seconds>(Clock::time_point::max() - now)) {
        return 0;
    }
    auto *rt = Runtime();
    if (rt == nullptr) {
        return 0;
    }
    std::unique_lock<std::mutex> lock(rt->mutex);
    TimerSlot *slot = rt->stopping ? nullptr : FindFreeSlot(*rt);
    if (slot == nullptr || !EnsureWorker(*rt)) {
        return 0;
    }
    const int id = AllocateIdLocked(*rt);
    if (id <= 0) {
        return 0;
    }
    // libc++ may copy/destroy inline std::function targets even on move.
    // Reserve the slot first so that their reentrant calls never hold this mutex.
    slot->busy = true;
    lock.unlock();
    slot->callback = std::move(func);
#ifdef HICOLLIE_LITE_SYSFREEZE_ENABLE
    slot->timeout.seconds = flag == XCOLLIE_FLAG_LOG ? timeout : 0;
    if (flag == XCOLLIE_FLAG_LOG) {
        constexpr size_t MAX_NAME = 63;
        slot->timeout.name.assign(name, 0, MAX_NAME);
        slot->timeout.tid = gettid();
    }
#endif
    lock.lock();
    slot->busy = false;
    slot->active = true;
    slot->id = id;
    slot->deadline = now + timeoutSec;
    slot->arg = arg;
    rt->cv.notify_one();
    return id;
}

void XCollie::CancelTimer(int id)
{
    if (id <= 0) {
        return;
    }
    auto *rt = Runtime();
    if (rt == nullptr) {
        return;
    }
    TimerSlot *taken = nullptr;
    {
        std::lock_guard<std::mutex> lock(rt->mutex);
        if (rt->stopping) {
            return;
        }
        const auto target = std::find_if(rt->slots.begin(), rt->slots.end(),
            [id](const TimerSlot &slot) { return slot.active && slot.id == id; });
        if (target != rt->slots.end()) {
            ClearSlotLocked(*target);
            taken = &(*target);
        }
    }
    if (taken != nullptr) {
        taken->callback = nullptr;
        std::lock_guard<std::mutex> lock(rt->mutex);
        taken->busy = false;
    }
}

int XCollie::SetTimerCount(const std::string &, unsigned int, int)
{
    return INVALID_ID;
}

void XCollie::TriggerTimerCount(const std::string &, bool, const std::string &) {}
} // end of namespace HiviewDFX
} // end of namespace OHOS
