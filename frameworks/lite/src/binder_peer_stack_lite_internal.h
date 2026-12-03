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
#ifndef RELIABILITY_BINDER_PEER_STACK_LITE_INTERNAL_H
#define RELIABILITY_BINDER_PEER_STACK_LITE_INTERNAL_H
#include "hicollie_fault_reporter.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <string>
#include <utility>
namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace Internal {
constexpr size_t MAX_BINDER_PEERS = 2;
constexpr size_t MAX_BINDER_NODE_BYTES = 128 * 1024;
constexpr size_t MAX_BINDER_PEER_TEXT = 64 * 1024;
constexpr int DECIMAL_RADIX = 10;
constexpr int HEX_RADIX = 16;
constexpr char HEX_DIGITS[] = "0123456789abcdef";
constexpr char DECIMAL_DIGITS[] = "0123456789";
constexpr char HEX_DIGITS_EXTENDED[] = "0123456789abcdefABCDEF";
constexpr char WHITESPACE_CHARS[] = " \t\r\n\v\f";
constexpr char DELETE_BYTE = 0x7F;
constexpr char MIN_PRINTABLE_BYTE = 0x20;
constexpr uint64_t NANOS_PER_SECOND = 1000000000ULL;
constexpr int NIBBLE_BITS = 4;
constexpr uint64_t NIBBLE_MASK = 15;
constexpr size_t WAIT_PREFIX_LENGTH = 5;
constexpr char SYNC_ROW_INDENT = '\t';

inline void LimitBinderPeerText(HiCollieBinderPeerStack &peer)
{
    if (peer.text.size() <= MAX_BINDER_PEER_TEXT) {
        return;
    }
    // Reject the whole oversized body; never cut it into apparently complete threads.
    peer.text.clear();
    peer.status = -EOVERFLOW;
    peer.truncated = true;
    peer.complete = false;
}

inline std::string TrimNewline(std::string name)
{
    if (!name.empty() && name.back() == '\n') {
        name.pop_back();
    }
    return name;
}

inline std::string BaseName(const std::string &path)
{
    const auto separator = path.find_last_of('/');
    return separator == std::string::npos ? path : path.substr(separator + 1);
}

inline std::string BinderProcessName(const std::string &cmdline, const std::string &comm)
{
    const std::string name = cmdline.substr(0, cmdline.find('\0'));
    return name.empty() ? TrimNewline(comm) : BaseName(name);
}

inline void AppendEscape(std::string &text, unsigned char value)
{
    text += "\\x";
    text += HEX_DIGITS[value >> NIBBLE_BITS];
    text += HEX_DIGITS[value & NIBBLE_MASK];
}

inline void AppendLogChar(std::string &text, unsigned char value)
{
    if (value < MIN_PRINTABLE_BYTE || value == DELETE_BYTE) {
        AppendEscape(text, value);
        return;
    }
    if (value == '\\' || value == '(' || value == ')' || value == ';') {
        text += '\\';
    }
    text += static_cast<char>(value);
}

inline std::string BinderLogName(const std::string &value)
{
    std::string text;
    for (unsigned char character : value) {
        AppendLogChar(text, character);
    }
    return text;
}

inline bool BinderNumber(const std::string &text, uint64_t &number, int base = DECIMAL_RADIX)
{
    const char *digits = base == HEX_RADIX ? HEX_DIGITS_EXTENDED : DECIMAL_DIGITS;
    if (text.empty() || text.find_first_not_of(digits) != std::string::npos) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    number = std::strtoull(text.c_str(), &end, base);
    return errno == 0 && end != nullptr && *end == '\0';
}

inline bool ParseEndpoint(const std::string &text, uint64_t &process, uint64_t &thread)
{
    const auto separator = text.find(':');
    if (separator == std::string::npos) {
        return false;
    }
    return BinderNumber(text.substr(0, separator), process) && BinderNumber(text.substr(separator + 1), thread);
}

inline bool EndpointInRange(uint64_t process, uint64_t thread)
{
    return process != 0 && process <= INT32_MAX && thread <= INT32_MAX;
}

inline bool BinderEndpoint(const std::string &text, pid_t &pid, uint32_t &tid)
{
    uint64_t process = 0;
    uint64_t thread = 0;
    if (!ParseEndpoint(text, process, thread) || !EndpointInRange(process, thread)) {
        return false;
    }
    pid = static_cast<pid_t>(process);
    tid = static_cast<uint32_t>(thread);
    return true;
}

inline bool SplitWait(const std::string &text, uint64_t &seconds, uint64_t &nanos)
{
    if (text.compare(0, WAIT_PREFIX_LENGTH, "wait:") != 0) {
        return false;
    }
    const auto separator = text.find('.', WAIT_PREFIX_LENGTH);
    if (separator == std::string::npos) {
        return false;
    }
    return BinderNumber(text.substr(WAIT_PREFIX_LENGTH, separator - WAIT_PREFIX_LENGTH), seconds) &&
           BinderNumber(text.substr(separator + 1), nanos);
}

inline bool WaitOverflow(uint64_t seconds, uint64_t nanos)
{
    return nanos >= NANOS_PER_SECOND || seconds > (UINT64_MAX - nanos) / NANOS_PER_SECOND;
}

inline bool BinderWait(const std::string &text, uint64_t &waitNs)
{
    uint64_t seconds = 0;
    uint64_t nanos = 0;
    if (!SplitWait(text, seconds, nanos) || WaitOverflow(seconds, nanos)) {
        return false;
    }
    // The kernel prints the raw nanosecond remainder with %u, without decimal padding.
    waitNs = seconds * NANOS_PER_SECOND + nanos;
    return true;
}

inline void TakeToken(const std::string &line, size_t begin, size_t end, size_t &pos, std::string &token)
{
    token.assign(line, begin, (end == std::string::npos) ? std::string::npos : (end - begin));
    pos = (end == std::string::npos) ? line.size() : end;
}

inline bool NextBinderToken(const std::string &line, size_t &pos, std::string &token)
{
    const size_t begin = line.find_first_not_of(WHITESPACE_CHARS, pos);
    if (begin == std::string::npos) {
        return false;
    }
    TakeToken(line, begin, line.find_first_of(WHITESPACE_CHARS, begin), pos, token);
    return true;
}

struct SyncRow {
    std::string from;
    std::string toWord;
    std::string to;
    std::string codeWord;
    std::string code;
    std::string wait;
    std::string unit;
};

inline bool ReadSyncRow(const std::string &line, SyncRow &row)
{
    // Sync rows begin with TAB. "async<TAB>" rows and process summary rows are excluded.
    if (line.empty() || line[0] != SYNC_ROW_INDENT) {
        return false;
    }
    size_t pos = 0;
    return NextBinderToken(line, pos, row.from) && NextBinderToken(line, pos, row.toWord) &&
           NextBinderToken(line, pos, row.to) && NextBinderToken(line, pos, row.codeWord) &&
           NextBinderToken(line, pos, row.code) && NextBinderToken(line, pos, row.wait) &&
           NextBinderToken(line, pos, row.unit) && line.find_first_not_of(WHITESPACE_CHARS, pos) == std::string::npos;
}

inline bool RowMatchesSource(const SyncRow &row, pid_t sourcePid, uint32_t sourceTid)
{
    pid_t fromPid = 0;
    uint32_t fromTid = 0;
    return row.toWord == "to" && row.codeWord == "code" && row.unit == "s" &&
           BinderEndpoint(row.from, fromPid, fromTid) && fromPid == sourcePid && fromTid == sourceTid;
}

inline bool FillPeerEndpoint(const SyncRow &row, HiCollieBinderPeerStack &peer)
{
    uint64_t operation = 0;
    if (!BinderEndpoint(row.to, peer.pid, peer.tid) || !BinderNumber(row.code, operation, HEX_RADIX) ||
        operation > UINT32_MAX || !BinderWait(row.wait, peer.waitNs)) {
        return false;
    }
    peer.transactionCode = static_cast<uint32_t>(operation);
    return true;
}

inline bool BinderTransaction(const std::string &line, pid_t sourcePid, uint32_t sourceTid,
                              HiCollieBinderPeerStack &peer)
{
    SyncRow row;
    if (!ReadSyncRow(line, row) || !RowMatchesSource(row, sourcePid, sourceTid)) {
        return false;
    }
    if (!FillPeerEndpoint(row, peer)) {
        return false;
    }
    peer.transactionLine = line;
    return true;
}

inline bool SameBinderTransaction(const HiCollieBinderPeerStack &left, const HiCollieBinderPeerStack &right)
{
    return left.pid == right.pid && left.tid == right.tid && left.transactionCode == right.transactionCode;
}

inline void ResetStalePeer(const HiCollieBinderPeerCollection &sample, HiCollieBinderPeerStack &peer)
{
    peer.status = sample.status != 0 ? sample.status : -ESTALE;
    peer.complete = false;
    peer.processName.clear();
    peer.text.clear();
}

inline void ValidateBinderTransaction(const HiCollieBinderPeerCollection &sample, HiCollieBinderPeerStack &peer)
{
    peer.transactionStillPresent = std::any_of(sample.peers.begin(), sample.peers.end(),
        [&peer](const HiCollieBinderPeerStack &row) { return SameBinderTransaction(row, peer); });
    if (!peer.transactionStillPresent) {
        ResetStalePeer(sample, peer);
    }
}

inline bool NextLine(const std::string &text, size_t &start, std::string &line)
{
    if (start >= text.size()) {
        return false;
    }
    const size_t end = text.find('\n', start);
    const size_t length = (end == std::string::npos) ? (text.size() - start) : (end - start);
    line.assign(text, start, length);
    start = (end == std::string::npos) ? text.size() : (end + 1);
    return true;
}

inline void AddPeer(HiCollieBinderPeerCollection &result, HiCollieBinderPeerStack &peer)
{
    const bool duplicated = std::any_of(result.peers.begin(), result.peers.end(),
        [&peer](const HiCollieBinderPeerStack &prior) { return SameBinderTransaction(prior, peer); });
    if (duplicated) {
        return;
    }
    if (result.peers.size() == MAX_BINDER_PEERS) {
        result.truncated = true;
        return;
    }
    result.peers.push_back(std::move(peer));
}

inline void CollectPeers(const std::string &text, HiCollieBinderPeerCollection &result)
{
    size_t start = 0;
    std::string line;
    while (NextLine(text, start, line)) {
        HiCollieBinderPeerStack peer;
        if (BinderTransaction(line, result.sourcePid, result.sourceTid, peer)) {
            AddPeer(result, peer);
        }
    }
}

inline void ParseBinderTransactions(const std::string &text, HiCollieBinderPeerCollection &result)
{
    result.peers.clear();
    result.truncated = false;
    if (text.size() > MAX_BINDER_NODE_BYTES) {
        result.status = -EOVERFLOW;
        return;
    }
    CollectPeers(text, result);
    result.status = result.peers.empty() ? -ENOENT : result.truncated ? -EOVERFLOW : 0;
}
} // end of namespace Internal
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
#endif