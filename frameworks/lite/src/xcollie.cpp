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
};

struct TimerRuntime;
void WorkerLoop(TimerRuntime *rt);

struct TimerRuntime {
    std::mutex mutex;
    std::condition_variable cv;
    pthread_t worker{};
    bool started = false;
    bool stopping = false;
    int nextId = 1;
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

TimerRuntime &Runtime()
{
    static std::array<RuntimeCell, RUNTIME_CELL_COUNT> cells{};
    const pid_t pid = getpid();
    for (auto &cell : cells) {
        if (cell.rt.ownerPid.load(std::memory_order_acquire) == pid) {
            return cell.rt;
        }
    }
    for (auto &cell : cells) {
        pid_t expected = 0;
        if (cell.rt.ownerPid.compare_exchange_strong(expected, pid, std::memory_order_acq_rel) ||
            expected == pid) {
            return cell.rt;
        }
    }
    return cells[RUNTIME_CELL_COUNT - 1].rt;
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
    for (size_t tries = 0; tries <= TIMER_CAPACITY; ++tries) {
        const int candidate = rt.nextId;
        rt.nextId = (rt.nextId == INT_MAX) ? 1 : (rt.nextId + 1);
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

void FireSlot(TimerRuntime *rt, TimerSlot *taken, void *firedArg)
{
    // Extract, release the slot, invoke, and destroy the callback strictly outside the mutex.
    XCollieCallback firedCb = std::move(taken->callback);
    taken->callback = nullptr;
    {
        std::lock_guard<std::mutex> reclaimLock(rt->mutex);
        taken->busy = false;
    }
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

XCollie::XCollie() = default;
XCollie::~XCollie() = default;

int XCollie::SetTimer(const std::string &name, unsigned int timeout, XCollieCallback func, void *arg, unsigned int flag)
{
    if (flag != XCOLLIE_FLAG_NOOP || name.empty() || timeout == 0) {
        return INVALID_ID;
    }
    const auto now = Clock::now();
    const auto timeoutSec = std::chrono::seconds(timeout);
    if (timeoutSec > std::chrono::duration_cast<std::chrono::seconds>(Clock::time_point::max() - now)) {
        return 0;
    }
    auto &rt = Runtime();
    XCollieCallback callback = std::move(func);
    std::lock_guard<std::mutex> lock(rt.mutex);
    TimerSlot *slot = rt.stopping ? nullptr : FindFreeSlot(rt);
    if (slot == nullptr) {
        return 0;
    }
    const int returnId = AllocateIdLocked(rt);
    if (returnId <= 0 || !EnsureWorker(rt)) {
        return 0;
    }
    slot->active = true;
    slot->id = returnId;
    slot->deadline = now + timeoutSec;
    slot->arg = arg;
    slot->callback = std::move(callback);
    rt.cv.notify_one();
    return returnId;
}

void XCollie::CancelTimer(int id)
{
    if (id <= 0) {
        return;
    }
    auto &rt = Runtime();
    TimerSlot *taken = nullptr;
    {
        std::lock_guard<std::mutex> lock(rt.mutex);
        if (rt.stopping) {
            return;
        }
        const auto target = std::find_if(rt.slots.begin(), rt.slots.end(),
            [id](const TimerSlot &slot) { return slot.active && slot.id == id; });
        if (target != rt.slots.end()) {
            ClearSlotLocked(*target);
            taken = &(*target);
        }
    }
    if (taken != nullptr) {
        taken->callback = nullptr;
        std::lock_guard<std::mutex> lock(rt.mutex);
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