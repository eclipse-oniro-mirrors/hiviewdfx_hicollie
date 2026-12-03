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
#ifndef RELIABILITY_HICOLLIE_LITE_LOG_H
#define RELIABILITY_HICOLLIE_LITE_LOG_H

#include <cstdint>

#ifdef __OHOS__
#include "hilog/log.h"
#else
#include <cstdarg>
#include <cstdio>
#include <string>
#endif

namespace OHOS {
namespace HiviewDFX {
constexpr uint32_t HICOLLIE_LITE_LOG_DOMAIN = 0xD002D06;
constexpr const char *HICOLLIE_LITE_LOG_TAG = "HiCollieLite";

#ifdef __OHOS__
template <typename... Args>
void HicollieLiteLogInfo(const char *format, Args... args)
{
    (void)HiLogPrint(LOG_CORE, LOG_INFO, HICOLLIE_LITE_LOG_DOMAIN, HICOLLIE_LITE_LOG_TAG, format, args...);
}
#else
namespace LiteInner {
constexpr const char *PUBLIC_PRIVACY_MARK = "%{public}";

inline std::string PlainFormat(const char *format)
{
    std::string text = format;
    size_t pos = text.find(PUBLIC_PRIVACY_MARK);
    while (pos != std::string::npos) {
        text.replace(pos, std::char_traits<char>::length(PUBLIC_PRIVACY_MARK), "%");
        pos = text.find(PUBLIC_PRIVACY_MARK, pos + 1);
    }
    return text;
}
} // namespace LiteInner

inline void HicollieLiteLogInfo(const char *format, ...)
{
    const std::string plain = LiteInner::PlainFormat(format);
    va_list args;
    va_start(args, format);
    (void)std::vfprintf(stdout, plain.c_str(), args);
    va_end(args);
    (void)std::fputc('\n', stdout);
    (void)std::fflush(stdout);
}
#endif
} // end of namespace HiviewDFX
} // end of namespace OHOS
#endif