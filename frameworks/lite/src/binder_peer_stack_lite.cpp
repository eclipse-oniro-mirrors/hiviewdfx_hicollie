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
#include "binder_peer_stack_lite_internal.h"
#include "fault_log_file_return.h"
#include "small_diagnostics.h"
#include <unistd.h>
namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace {
#ifdef HICOLLIE_FAULT_BINDER_PEER_CAPTURE_ENABLE
constexpr uint64_t CAPTURE_BUDGET_NS = 3000000000ULL;
std::string ProcPath(pid_t pid, const char *suffix)
{
    return "/proc/" + std::to_string(pid) + suffix;
}
bool ReadStatusUid(const std::string &path, uid_t &uid, pid_t expectedTgid = 0)
{
    int error = 0;
    const auto status = SmallDiagnostics::ReadBounded(path, 16384, error);
    if (error != 0) {
        return false;
    }
    uint64_t realUid = 0;
    const auto uidText = SmallDiagnostics::Field(status, "Uid");
    if (uidText.empty() || !SmallDiagnostics::Unsigned(uidText, realUid) || realUid > UINT32_MAX) {
        return false;
    }
    if (expectedTgid > 0 && SmallDiagnostics::Field(status, "Tgid") != std::to_string(expectedTgid)) {
        return false;
    }
    uid = static_cast<uid_t>(realUid);
    return true;
}
std::string ReadProcessName(pid_t pid)
{
    int error = 0;
    const auto cmdline = SmallDiagnostics::ReadBounded(ProcPath(pid, "/cmdline"), 4096, error);
    if (error == 0) {
        const auto name = Internal::BinderProcessName(cmdline, "");
        if (!name.empty()) {
            return name;
        }
    }
    const auto comm = SmallDiagnostics::ReadBounded(ProcPath(pid, "/comm"), 64, error);
    return error == 0 ? Internal::BinderProcessName("", comm) : std::string();
}
bool IdentityMatches(pid_t pid, uid_t uid)
{
    uid_t observedUid = 0;
    return ReadStatusUid(ProcPath(pid, "/status"), observedUid) && observedUid == uid;
}
bool ReadPeerIdentity(HiCollieBinderPeerStack &peer, bool matchExistingUid)
{
    const auto path = peer.tid == 0 ? ProcPath(peer.pid, "/status")
                                    : ProcPath(peer.pid, "/task/") + std::to_string(peer.tid) + "/status";
    uid_t observedUid = 0;
    if (!ReadStatusUid(path, observedUid, peer.tid != 0 ? peer.pid : 0)) {
        return false;
    }
    if (matchExistingUid) {
        return observedUid == peer.uid;
    }
    peer.uid = observedUid;
    return true;
}
void InvalidatePeer(HiCollieBinderPeerStack &peer, bool clearText = false)
{
    peer.status = -ESTALE;
    peer.identityVerified = false;
    peer.complete = false;
    peer.processName.clear();
    if (clearText) {
        peer.text.clear();
    }
}
bool SourceMatchesOrInvalidate(const HiCollieFaultReportInput &input, HiCollieBinderPeerCollection &peers)
{
    if (IdentityMatches(input.pid, input.uid)) {
        return true;
    }
    peers.status = -ESTALE;
    peers.peers.clear();
    peers.sourceProcessName.clear();
    return false;
}
HiCollieBinderPeerCollection ReadTransactions(const HiCollieFaultReportInput &input)
{
    HiCollieBinderPeerCollection result;
    result.sourcePid = input.pid;
    result.sourceTid = input.tid;
    result.requestId = input.requestId;
    result.sampleBeginNs = SmallDiagnostics::ClockNs(CLOCK_MONOTONIC);
    int error = 0;
    const auto text = SmallDiagnostics::ReadBounded("/proc/transaction_proc", Internal::MAX_BINDER_NODE_BYTES, error);
    result.sampleEndNs = SmallDiagnostics::ClockNs(CLOCK_MONOTONIC);
    if (error != 0) {
        result.status = -error;
        return result;
    }
    Internal::ParseBinderTransactions(text, result);
    return result;
}
void CapturePeer(const HiCollieFaultReportInput &input, uint64_t deadline, HiCollieBinderPeerStack &peer)
{
    HiCollieFaultReportInput request = input;
    request.pid = peer.pid;
    request.tid = peer.tid == 0 ? static_cast<uint32_t>(peer.pid) : peer.tid;
    request.uid = peer.uid;
    request.captureDeadlineNs = deadline;
    const auto process = HiCollieFaultReporter::CaptureProcessStack(request);
    peer.status = process.status;
    peer.beginNs = process.beginNs;
    peer.endNs = process.endNs;
    peer.truncated = process.truncated;
    peer.complete = process.complete;
    peer.identityVerified = ReadPeerIdentity(peer, true);
    if (!peer.identityVerified) {
        InvalidatePeer(peer);
        return;
    }
    peer.text = process.text;
    Internal::LimitBinderPeerText(peer);
}
#endif
} // namespace
HiCollieBinderPeerCollection HiCollieFaultReporter::ReadBinderPeerSnapshot(const HiCollieFaultReportInput &input)
{
    HiCollieBinderPeerCollection peers;
#ifdef HICOLLIE_FAULT_BINDER_PEER_CAPTURE_ENABLE
    // Only the existing authorized service owns the node. Applications cannot read it or choose a peer PID.
    const uid_t uid = getuid();
    if (!IsSmallFaultLogBroker(uid) || geteuid() != uid) {
        peers.status = -EACCES;
        return peers;
    }
    if (!SourceMatchesOrInvalidate(input, peers)) {
        return peers;
    }
    peers = ReadTransactions(input);
    if (!peers.peers.empty()) {
        peers.sourceProcessName = ReadProcessName(input.pid);
    }
    for (auto &peer : peers.peers) {
        if (!ReadPeerIdentity(peer, false)) {
            peer.status = -ESTALE;
            continue;
        }
        peer.processName = ReadProcessName(peer.pid);
        peer.identityVerified = true;
    }
    (void)SourceMatchesOrInvalidate(input, peers);
#else
    (void)input;
#endif
    return peers;
}
void HiCollieFaultReporter::CaptureBinderPeerSnapshot(const HiCollieFaultReportInput &input,
                                                      HiCollieBinderPeerCollection &peers)
{
#ifdef HICOLLIE_FAULT_BINDER_PEER_CAPTURE_ENABLE
    if (peers.peers.empty()) {
        return;
    }
    const uint64_t deadline = input.captureDeadlineNs != 0 ? input.captureDeadlineNs
                              : input.observedMonotonicNs <= UINT64_MAX - CAPTURE_BUDGET_NS
                                  ? input.observedMonotonicNs + CAPTURE_BUDGET_NS
                                  : 0;
    if (!SourceMatchesOrInvalidate(input, peers)) {
        return;
    }
    const auto before = ReadTransactions(input);
    for (auto &peer : peers.peers) {
        Internal::ValidateBinderTransaction(before, peer);
        if (!peer.identityVerified || !peer.transactionStillPresent) {
            continue;
        }
        const uint64_t now = SmallDiagnostics::ClockNs(CLOCK_MONOTONIC);
        if (now == 0 || now >= deadline || deadline - now <= 1000000000ULL) {
            peer.status = -ETIMEDOUT;
            continue;
        }
        CapturePeer(input, deadline, peer);
    }
    const auto after = ReadTransactions(input);
    for (auto &peer : peers.peers) {
        Internal::ValidateBinderTransaction(after, peer);
    }
    (void)SourceMatchesOrInvalidate(input, peers);
#else
    (void)input;
    (void)peers;
#endif
}
std::string HiCollieFaultReporter::BinderPeerReport(const HiCollieBinderPeerCollection &peers)
{
    std::string transactions;
    std::string names;
    std::string stacks;
    std::vector<pid_t> namedPids;
    auto addName = [&names, &namedPids](pid_t pid, const std::string &name) {
        if (name.empty() || std::find(namedPids.begin(), namedPids.end(), pid) != namedPids.end()) {
            return;
        }
        names += std::to_string(pid) + "(" + Internal::BinderLogName(name) + ");";
        namedPids.push_back(pid);
    };
    for (const auto &peer : peers.peers) {
        if (!peer.identityVerified) {
            continue;
        }
        if (!peer.transactionLine.empty()) {
            transactions += peer.transactionLine + "\n";
        }
        if (!peer.transactionStillPresent) {
            transactions += "Binder peer status: transaction=NOT_CURRENT, result=" + std::to_string(peer.status) + "\n";
            continue;
        }
        transactions += "Binder peer status: transaction=CURRENT, result=" + std::to_string(peer.status) +
                        ", completeness=" + (peer.complete ? "COMPLETE" : "PARTIAL") +
                        ", truncated=" + (peer.truncated ? "1" : "0") + "\n";
        addName(peers.sourcePid, peers.sourceProcessName);
        addName(peer.pid, peer.processName);
        if (peer.text.empty()) {
            continue;
        }
        stacks += "Binder catcher stacktrace, type is peer, pid : " + std::to_string(peer.pid) +
                  "\nPid:" + std::to_string(peer.pid) + "\nUid:" + std::to_string(peer.uid) + "\n" + peer.text;
    }
    if (transactions.empty() && stacks.empty()) {
        return {};
    }
    return "BinderCatcher --\n\n" + transactions +
           (names.empty() ? std::string() : "\nBINDER_PROC_NAME: " + names + "\n") +
           (stacks.empty() ? std::string() : "\nPeerBinder Stacktrace --\n\n" + stacks);
}

} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
