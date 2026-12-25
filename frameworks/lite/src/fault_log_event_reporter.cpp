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
#include <unistd.h>
#include "hicollie_lite_log.h"
#include "hisysevent_c.h"

namespace OHOS {
namespace HiviewDFX {
namespace Lite {
namespace {
template<size_t N>
HiSysEventParam Parameter(const char (&key)[N], int32_t value)
{
    HiSysEventParam param{};
    static_assert(N <= sizeof(param.name), "Event key exceeds the HiSysEvent limit");
    std::copy_n(key, N, param.name);
    param.t = HISYSEVENT_INT32;
    param.v.i32 = value;
    return param;
}

template<size_t N>
HiSysEventParam Parameter(const char (&key)[N], const std::string &value)
{
    HiSysEventParam param{};
    static_assert(N <= sizeof(param.name), "Event key exceeds the HiSysEvent limit");
    std::copy_n(key, N, param.name);
    param.t = HISYSEVENT_STRING;
    param.v.s = const_cast<char *>(value.c_str());
    return param;
}
} // namespace

void SendSysFreeze(const std::string &process, const std::string &reason, const std::string &message,
                   uint64_t timeMs, const std::string &path)
{
    const std::string time = std::to_string(timeMs);
    // Keep every borrowed string alive until HiSysEvent_Write has encoded the event.
    HiSysEventParam params[] = {
        Parameter("PID", getpid()),
        Parameter("UID", static_cast<int32_t>(getuid())),
        Parameter("LOG_PATH", path),
        Parameter("MODULE", process),
        Parameter("PROCESS_NAME", process),
        Parameter("REASON", reason),
        Parameter("MSG", message),
        Parameter("EVENT_TIME", time),
        Parameter("SUB_EVENT_TYPE", reason),
    };
    const int status = HiSysEvent_Write(__FUNCTION__, __LINE__, "RELIABILITY", "SYS_FREEZE",
                                        HISYSEVENT_FAULT, params, sizeof(params) / sizeof(params[0]));
    HicollieLiteLogInfo("SMALL_FAULT_EVENT_SEND name=SYS_FREEZE attempts=1 status=%{public}d LOG_PATH=%{public}s",
                        status, path.c_str());
}
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
