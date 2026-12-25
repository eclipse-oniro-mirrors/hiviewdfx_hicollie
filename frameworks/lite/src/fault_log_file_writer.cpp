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
#include "fault_log_file_writer.h"

#include <algorithm>
#include <ctime>
#include <unistd.h>
#include "fault_log_fd.h"
#include "hicollie_fault_reporter.h"
#include "hicollie_lite_log.h"
#include "small_log_format.h"

namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace {
constexpr uint64_t NS_PER_MS = 1000000;
constexpr uint64_t MS_PER_SEC = 1000;
constexpr size_t MAX_REPORT_BYTES = 1024 * 1024;
constexpr uint64_t MAX_TIMESTAMP_MS = 9999999999999ULL;

std::string SingleLine(std::string text)
{
    for (auto &ch : text) {
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) {
            ch = ' ';
        }
    }
    return text;
}

std::string ProcessName()
{
    int error = 0;
    std::string name = SmallDiagnostics::ReadBounded("/proc/self/comm", MAX_PROCESS_NAME_BYTES, error);
    if (!name.empty() && name.back() == '\n') {
        name.pop_back();
    }
    return name.empty() ? "UNKNOWN" : SingleLine(name);
}

std::string Timestamp(uint64_t timeMs)
{
    const time_t seconds = static_cast<time_t>(timeMs / MS_PER_SEC);
    struct tm calendar {};
    char date[32]{};
    if (localtime_r(&seconds, &calendar) == nullptr ||
        strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &calendar) == 0) {
        return std::to_string(timeMs);
    }
    const std::string millis = std::to_string(MS_PER_SEC + timeMs % MS_PER_SEC);
    return std::string(date) + "." + millis.substr(1);
}

std::string FormatReport(const HiCollieFaultReportInput &input, const HiCollieProcessStack &stack,
                         const std::string &process, const std::string &reason, const std::string &message)
{
    std::string report = SmallDiagnostics::LogPreamble();
    report += "Timestamp:" + Timestamp(input.reportedRealtimeNs / NS_PER_MS) +
              "\nModule name:" + process + "\nProcess name:" + process +
              "\nPid:" + std::to_string(input.pid) + "\nUid:" + std::to_string(input.uid) +
              "\nReason:" + reason + "\n" + message + "\n";
    const auto peers = HiCollieFaultReporter::BinderPeerReport(stack.binderPeers);
    if (!peers.empty()) {
        report += "Binder transaction info:\n" + peers;
    }
    if (!stack.text.empty()) {
        report += "Process stacktrace:\n" + stack.text + "\n";
    }
    report += "Capture status: source=LOCAL_DUMP_CATCH, result=" + std::to_string(stack.status) +
              ", completeness=" + (stack.complete ? "COMPLETE" : "PARTIAL") +
              ", beginNs=" + std::to_string(stack.beginNs) + ", endNs=" + std::to_string(stack.endNs) + "\n";
    return report;
}
} // namespace

void WriteSysFreeze(const SysFreezeTimeout &timeout)
{
    HiCollieFaultReportInput input;
    input.pid = getpid();
    input.uid = getuid();
    if (!IsSysFreezeService(input.uid) || geteuid() != input.uid || timeout.tid <= 0 ||
        timeout.observedNs == 0 || timeout.realtimeNs < NS_PER_MS || timeout.name.empty()) {
        HicollieLiteLogInfo("SYS_FREEZE %{public}s", "invalid service or timeout");
        return;
    }
    // The only caller is the per-process report worker. Keep filenames distinct
    // when several timers expire in the same millisecond, even on clock rollback.
    static uint64_t lastMs = 0;
    const uint64_t timeMs = std::max(timeout.realtimeNs / NS_PER_MS, lastMs + 1);
    if (timeMs > MAX_TIMESTAMP_MS) {
        HicollieLiteLogInfo("SYS_FREEZE %{public}s", "invalid timestamp");
        return;
    }
    lastMs = timeMs;
    input.requestId = timeMs;
    input.tid = static_cast<uint32_t>(timeout.tid);
    input.observedMonotonicNs = timeout.observedNs;
    input.reportedRealtimeNs = timeMs * NS_PER_MS;
    const auto name = SingleLine(timeout.name);
    name.copy(input.name.data(), input.name.size() - 1);
    const auto process = ProcessName();
    const auto reason = "SERVICE_TIMEOUT, XCollie " + name;
    const auto message = "XCollie timeout: " + std::to_string(timeout.seconds) +
                         "s, tid=" + std::to_string(input.tid);
    const auto stack = HiCollieFaultReporter::CaptureProcessAndBinder(input);
    const auto report = FormatReport(input, stack, process, reason, message);
    FaultLoggerdRequest request{};
    request.type = SYS_FREEZE;
    request.pid = input.pid;
    request.tid = timeout.tid;
    request.time = timeMs;
    std::string path;
    if (report.size() > MAX_REPORT_BYTES || !FaultLogFd::Persist(request, report, path)) {
        HicollieLiteLogInfo("SYS_FREEZE %{public}s", "failed to persist report");
        return;
    }
    HicollieLiteLogInfo("FREEZE_FINAL category=sysfreeze log_path=%{public}s", path.c_str());
#ifdef HICOLLIE_SYSFREEZE_HISYSEVENT_ENABLE
    SendSysFreeze(process, reason, message, timeMs, path);
#endif
}

namespace FaultLogFd {
bool WriteContent(int fd, const std::string &content)
{
    size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t count = write(fd, content.data() + offset, content.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    return true;
}

bool Persist(FaultLoggerdRequest request, const std::string &content, std::string &path)
{
    path.clear();
    const int fd = RequestFileDescriptorEx(&request);
    if (fd < 0) {
        return false;
    }
    std::string resolved;
    const bool written = GuardDescriptor(fd) && ResolveFaultLogFdPath(fd, resolved) &&
        WriteContent(fd, content) && SyncDescriptor(fd);
    const int closed = close(fd); // Even on EINTR the descriptor must not be retried.
    if (!written || closed != 0) {
        return false;
    }
    path = std::move(resolved);
    return true;
}
} // end of namespace FaultLogFd
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
