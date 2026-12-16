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
#ifndef RELIABILITY_LITE_FAULT_LOG_FD_H
#define RELIABILITY_LITE_FAULT_LOG_FD_H

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include "faultloggerd_client.h"
#include "fault_log_file_return.h"

namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace FaultLogFd {
inline bool GuardDescriptor(int fd)
{
    struct stat info {};
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size != 0) {
        return false;
    }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        return false;
    }
    return lseek(fd, 0, SEEK_CUR) == 0;
}

inline bool WriteContent(int fd, const std::string &content)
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

inline bool SyncDescriptor(int fd)
{
    int syncRet = 0;
    do {
        syncRet = fsync(fd);
    } while (syncRet != 0 && errno == EINTR);
    return syncRet == 0;
}

// Only a fully persisted file may be referenced by an event. The caller
// owns the request, body, format and event; faultloggerd owns the path.
inline bool Persist(FaultLoggerdRequest request, const std::string &content, std::string &path)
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
#endif
