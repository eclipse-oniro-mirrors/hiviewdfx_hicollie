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
#include "core_process_kernel_heartbeat.h"
#include "hicollie_lite_log.h"
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <unistd.h>
namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace {
constexpr const char *USERLIST = "/sys/kernel/hungtask/userlist";
constexpr uint64_t SECOND_NS = 1000000000ULL;
constexpr unsigned MAX_REGISTER_ATTEMPTS = 3;
constexpr uid_t SYSTEM_UID = 7;
struct HeartbeatState {
    int fd = -1;
    pid_t pid = 0;
    uid_t uid = 0;
    bool checked = false;
    bool eligible = false;
    bool registered = false;
    bool kickConfirmed = false;
    unsigned attempts = 0;
    uint64_t nextNs = 0;
};
std::mutex g_stateMutex;
HeartbeatState g_state;
bool Eligible()
{
    return getuid() == SYSTEM_UID && geteuid() == SYSTEM_UID && getppid() == 1;
}
bool Send(const char *command, int *error = nullptr)
{
    if (error != nullptr) {
        *error = 0;
    }
    const size_t size = std::strlen(command);
    ssize_t count = 0;
    for (unsigned retry = 0; retry < MAX_REGISTER_ATTEMPTS; ++retry) {
        count = write(g_state.fd, command, size);
        if (count >= 0 || errno != EINTR) {
            break;
        }
    }
    if (count < 0 && error != nullptr) {
        *error = errno;
    }
    return count == ssize_t(size);
}

bool Register(int &error, const char *&stage)
{
    stage = "OPEN";
    g_state.fd = open(USERLIST, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (g_state.fd < 0) {
        error = errno;
        return false;
    }
    stage = "REGISTER";
    const std::string command = std::string("on,") + std::to_string(SMALL_DIAGNOSTICS_KERNEL_HEARTBEAT_TIMEOUT_SEC);
    return Send(command.c_str(), &error);
}

void Close()
{
    if (g_state.fd >= 0) {
        close(g_state.fd);
        g_state.fd = -1;
    }
    g_state.registered = false;
    g_state.kickConfirmed = false;
}

void LogRegistered()
{
    HicollieLiteLogInfo("CORE_KERNEL_HEARTBEAT registration=REGISTERED pid=%{public}d uid=%{public}u "
                        "timeout_sec=%{public}u kick_sec=%{public}u",
                        g_state.pid, g_state.uid, SMALL_DIAGNOSTICS_KERNEL_HEARTBEAT_TIMEOUT_SEC,
                        SMALL_DIAGNOSTICS_KERNEL_HEARTBEAT_KICK_SEC);
}

void LogRegisterFailed(int error, const char *stage)
{
    const char *reason = error != 0 ? "SYSCALL" : "SHORT_WRITE";
    HicollieLiteLogInfo("CORE_KERNEL_HEARTBEAT registration=FAILED pid=%{public}d errno=%{public}d "
                        "stage=%{public}s reason=%{public}s",
                        g_state.pid, error, stage, reason);
}

bool RegisterOnce(uint64_t nowNs)
{
    int error = 0;
    const char *stage = nullptr;
    if (!Register(error, stage)) {
        Close();
        g_state.nextNs = nowNs + SECOND_NS;
        LogRegisterFailed(error, stage);
        return false;
    }
    g_state.registered = true;
    LogRegistered();
    return true;
}

bool KickOnce(uint64_t nowNs)
{
    if (g_state.kickConfirmed) {
        return true;
    }
    if (!Send("kick")) {
        Close();
        g_state.nextNs = nowNs + SECOND_NS;
        return false;
    }
    g_state.kickConfirmed = true;
    HicollieLiteLogInfo("CORE_KERNEL_HEARTBEAT kick=CONFIRMED pid=%{public}d", g_state.pid);
    return true;
}
} // namespace
void PollCoreProcessKernelHeartbeat(uint64_t nowNs)
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_state.checked) {
        g_state.pid = getpid();
        g_state.uid = getuid();
        g_state.checked = true;
        g_state.eligible = Eligible();
    }
    if (!g_state.eligible || nowNs < g_state.nextNs) {
        return;
    }
    if (!g_state.registered) {
        if (g_state.attempts++ >= MAX_REGISTER_ATTEMPTS) {
            return;
        }
        if (!RegisterOnce(nowNs)) {
            return;
        }
    } else if (!KickOnce(nowNs)) {
        return;
    }
    g_state.nextNs = nowNs + uint64_t(SMALL_DIAGNOSTICS_KERNEL_HEARTBEAT_KICK_SEC) * SECOND_NS;
}
void StopCoreProcessKernelHeartbeat()
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_state.fd >= 0) {
        (void)Send("off");
    }
    Close();
    g_state = {};
}
uint64_t NextCoreProcessKernelHeartbeatDeadline()
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_state.checked) {
        return 0;
    }
    if (!g_state.eligible || (!g_state.registered && g_state.attempts >= MAX_REGISTER_ATTEMPTS)) {
        return UINT64_MAX;
    }
    return g_state.nextNs;
}
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS