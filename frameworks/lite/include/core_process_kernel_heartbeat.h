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
#ifndef RELIABILITY_CORE_PROCESS_KERNEL_HEARTBEAT_H
#define RELIABILITY_CORE_PROCESS_KERNEL_HEARTBEAT_H
#include <cstdint>
namespace OHOS {
namespace HiviewDFX {
namespace Lite {
// Only the designated poller drives this process-owned adapter, outside locks.
void PollCoreProcessKernelHeartbeat(uint64_t nowNs);
uint64_t NextCoreProcessKernelHeartbeatDeadline();
void StopCoreProcessKernelHeartbeat();
} // end of namespace Lite
} // end of namespace HiviewDFX
} // end of namespace OHOS
#endif
