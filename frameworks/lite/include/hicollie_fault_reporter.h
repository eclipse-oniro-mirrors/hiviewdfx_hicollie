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
#ifndef RELIABILITY_HICOLLIE_FAULT_REPORTER_H
#define RELIABILITY_HICOLLIE_FAULT_REPORTER_H

#include <array>
#include <cerrno>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <vector>

namespace OHOS {
namespace HiviewDFX {
namespace Lite {
constexpr size_t MAX_PROCESS_NAME_BYTES = 64;

struct HiCollieFaultReportInput {
    pid_t pid = 0;
    uint32_t tid = 0;
    uid_t uid = 0;
    uint64_t requestId = 0;
    uint64_t observedMonotonicNs = 0;
    uint64_t captureDeadlineNs = 0;
    uint64_t reportedRealtimeNs = 0;
    std::array<char, MAX_PROCESS_NAME_BYTES> name{};
};

struct HiCollieBinderPeerStack {
    pid_t pid = 0;
    uint32_t tid = 0;
    uid_t uid = 0;
    uint32_t transactionCode = 0;
    uint64_t waitNs = 0;
    int status = -ENODATA;
    uint64_t beginNs = 0;
    uint64_t endNs = 0;
    bool identityVerified = false;
    bool transactionStillPresent = false;
    bool complete = false;
    bool truncated = false;
    std::string text;
    std::string transactionLine;
    std::string processName;
};

struct HiCollieBinderPeerCollection {
    int status = -ENOTSUP;
    pid_t sourcePid = 0;
    uint32_t sourceTid = 0;
    uint64_t requestId = 0;
    uint64_t sampleBeginNs = 0;
    uint64_t sampleEndNs = 0;
    bool truncated = false;
    std::vector<HiCollieBinderPeerStack> peers;
    std::string sourceProcessName;
};

struct HiCollieProcessStack {
    int status = -ENOTSUP;
    uint64_t beginNs = 0;
    uint64_t endNs = 0;
    bool complete = false;
    bool truncated = false;
    std::string text;
    HiCollieBinderPeerCollection binderPeers;
};

// Service-worker single-pass process + optional Binder peer stack capture.
class HiCollieFaultReporter final {
public:
    static HiCollieProcessStack CaptureProcessStack(const HiCollieFaultReportInput &input);
    static HiCollieProcessStack CaptureProcessAndBinder(const HiCollieFaultReportInput &input);
    static std::string BinderPeerReport(const HiCollieBinderPeerCollection &peers);

private:
    static HiCollieBinderPeerCollection ReadBinderPeerSnapshot(const HiCollieFaultReportInput &input);
    static void CaptureBinderPeerSnapshot(const HiCollieFaultReportInput &input, HiCollieBinderPeerCollection &peers);
};
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
#endif