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
#ifndef RELIABILITY_LITE_SYSFREEZE_FILE_WRITER_H
#define RELIABILITY_LITE_SYSFREEZE_FILE_WRITER_H

#include <cstdint>
#include <string>
#include <sys/types.h>

namespace OHOS {
namespace HiviewDFX {
namespace Lite {
// Owned values only. Never pass the callback or the caller's context to the I/O worker.
struct SysFreezeTimeout {
    std::string name;
    pid_t tid = 0;
    unsigned int seconds = 0;
    uint64_t observedNs = 0;
    uint64_t realtimeNs = 0;
};

void WriteSysFreeze(const SysFreezeTimeout &timeout);

#ifdef HICOLLIE_SYSFREEZE_HISYSEVENT_ENABLE
void SendSysFreeze(const std::string &process, const std::string &reason, const std::string &message,
                   uint64_t timeMs, const std::string &path);
#endif
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
#endif
