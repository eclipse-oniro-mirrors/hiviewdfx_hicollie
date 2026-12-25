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
#include "hicollie_fault_reporter.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <ctime>
#include <string>
#include <unistd.h>
#include <utility>
#include "small_diagnostics.h"
#ifdef HICOLLIE_FAULT_PROCESS_CAPTURE_ENABLE
#include "dfx_dump_catcher.h"
#endif

namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace {
constexpr uint64_t CAPTURE_BUDGET_NS = 3000000000ULL;
constexpr size_t MAX_PROCESS_TEXT = 768 * 1024;
constexpr size_t MAX_STATUS_BYTES = 16384;
constexpr uint64_t NANOS_PER_MILLI = 1000000ULL;
constexpr uint64_t MAX_DUMP_MS = 3000;
constexpr uint64_t MIN_REMAINING_MS = 1000;

uint64_t NowNs()
{
    return SmallDiagnostics::ClockNs(CLOCK_MONOTONIC);
}

bool Valid(const HiCollieFaultReportInput &input)
{
    return input.pid > 0 && input.tid > 0 && input.tid <= INT32_MAX && input.requestId != 0 &&
           input.observedMonotonicNs != 0 && input.reportedRealtimeNs != 0 && input.name[0] != 0 &&
           std::memchr(input.name.data(), 0, input.name.size()) != nullptr;
}

bool SameIdentity(const HiCollieFaultReportInput &input)
{
    int error = 0;
    const std::string path = "/proc/" + std::to_string(input.pid) + "/status";
    const auto uid = SmallDiagnostics::Field(SmallDiagnostics::ReadBounded(path, MAX_STATUS_BYTES, error), "Uid");
    return error == 0 && !uid.empty() && uid == std::to_string(input.uid);
}

uint64_t CaptureDeadline(const HiCollieFaultReportInput &input)
{
    if (input.captureDeadlineNs != 0) {
        return input.captureDeadlineNs;
    }
    return input.observedMonotonicNs <= UINT64_MAX - CAPTURE_BUDGET_NS ? input.observedMonotonicNs + CAPTURE_BUDGET_NS
                                                                       : 0;
}
} // namespace

HiCollieProcessStack HiCollieFaultReporter::CaptureProcessStack(const HiCollieFaultReportInput &input)
{
    HiCollieProcessStack result;
    if (!Valid(input)) {
        result.status = -EINVAL;
        return result;
    }
    if (!SameIdentity(input)) {
        result.status = -ESTALE;
        return result;
    }
#ifdef HICOLLIE_FAULT_PROCESS_CAPTURE_ENABLE
    const uint64_t deadline = CaptureDeadline(input);
    DfxDumpCatcher catcher;
    result.beginNs = NowNs();
    if (deadline <= result.beginNs) {
        result.status = -ETIMEDOUT;
        result.endNs = NowNs();
        return result;
    }
    const uint64_t now = NowNs();
    const uint64_t remainingMs = now < deadline ? (deadline - now) / NANOS_PER_MILLI : 0;
    if (remainingMs > MIN_REMAINING_MS) {
        const unsigned int budgetMs = static_cast<unsigned int>(std::min<uint64_t>(remainingMs, MAX_DUMP_MS));
        result.status = catcher.DumpCatchWithTimeout(input.pid, result.text, budgetMs, 0, false).first;
    } else {
        result.status = -ETIMEDOUT;
    }
    result.complete = (result.status == 0 && !result.text.empty());
    result.endNs = NowNs();
    if (result.endNs >= deadline) {
        result.complete = false;
        result.status = -ETIMEDOUT;
    }
    if (!SameIdentity(input)) {
        result = {};
        result.status = -ESTALE;
    } else if (result.text.size() > MAX_PROCESS_TEXT) {
        result.text.clear();
        result.truncated = true;
        result.complete = false;
        result.status = -EOVERFLOW;
    }
#endif
    return result;
}

HiCollieProcessStack HiCollieFaultReporter::CaptureProcessAndBinder(const HiCollieFaultReportInput &input)
{
    auto peers = ReadBinderPeerSnapshot(input);
    auto process = CaptureProcessStack(input);
    CaptureBinderPeerSnapshot(input, peers);
    process.binderPeers = std::move(peers);
    return process;
}
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS