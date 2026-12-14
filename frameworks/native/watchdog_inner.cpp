/*
 * Copyright (c) 2021-2022 Huawei Device Co., Ltd.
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

#include "watchdog_inner.h"

#include <cerrno>
#include <cstdarg>
#include <climits>
#include <cstdio>
#include <mutex>

#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <csignal>
#include <string>

#include <securec.h>
#include <dlfcn.h>
#include "musl_preinit_common.h"
#include "backtrace_local.h"
#ifdef HISYSEVENT_ENABLE
#include "hisysevent.h"
#endif
#include "ipc_skeleton.h"
#include "xcollie_utils.h"
#include "dfx_define.h"
#include "parameter.h"
#include "parameters.h"
#include "file_ex.h"
#include "sample_stack_map.h"
#include "xcollie_ffrt_task.h"
#include "event_handler.h"
#include "watchdog_sanitizer_unwind.h"

typedef void(*ThreadInfoCallBack)(char* buf, size_t len, void* ucontext);
extern "C" void SetThreadInfoCallback(ThreadInfoCallBack func) __attribute__((weak));
extern "C" int DfxNotifyWatchdogThreadStart(const char* signalStr) __attribute__((weak));
extern "C" int DfxNotifySetExitCatchAbort(bool enable, bool isDebuggable) __attribute__((weak));
namespace OHOS {
namespace HiviewDFX {
namespace {
enum DumpStackState {
    DEFAULT = 0,
    COMPLETE = 1,
    SAMPLE_COMPLETE = 2
};
enum CatchLogType {
    LOGTYPE_NONE = 0,
    LOGTYPE_SAMPLE_STACK = 1,
    LOGTYPE_COLLECT_TRACE = 2
};
constexpr int32_t MINUTE_TO_SECONDS = 60;
constexpr int32_t SECONDS_TO_MILLISEC = 1000;
constexpr const char* STACK_CHECKER = "ThreadSampler";
constexpr const char* TRACE_CHECKER = "TraceCollector";
constexpr const char* FREEZE_SAMPLE = "FreezeSampler";
constexpr int ONE_DAY_LIMIT = 24 * 60 * 60 * 1000;
constexpr int ONE_HOUR_LIMIT = 60 * 60 * 1000;
constexpr int MILLISEC_TO_NANOSEC = 1000 * 1000;
constexpr int FFRT_BUFFER_SIZE = 512 * 1024;
constexpr int DETECT_STACK_COUNT = 2;
constexpr size_t COLLECT_STACK_COUNT = 10;
constexpr int COLLECT_TRACE_MIN = 1;
constexpr int COLLECT_TRACE_MAX = 20;
constexpr int DURATION_TIME = 150;
constexpr int DISTRIBUTE_TIME = 2000;
constexpr int DUMPTRACE_TIME = 450;
constexpr const char* KEY_SCB_STATE = "com.ohos.sceneboard";
#ifdef KICK_WATCHDOG_ENABLE
constexpr const char* MEDIA_SERVICE = "media_service";
#endif
constexpr uint64_t DEFAULT_TIMEOUT = 60 * 1000;
#ifdef FFRT_CALLBACK_TIME_SEC
constexpr uint32_t FFRT_CALLBACK_TIME = FFRT_CALLBACK_TIME_SEC * 1000;
#else
constexpr uint32_t FFRT_CALLBACK_TIME = 30 * 1000;
#endif
constexpr uint32_t TIME_MS_TO_S = 1000;
constexpr int SAMPLE_STACK_INTERVAL_DIVISOR = 11;
constexpr int SAMPLE_STACK_MAX_COUNT = 10;
constexpr uint32_t FFRT_SAMPLE_INTERVAL = FFRT_CALLBACK_TIME / SAMPLE_STACK_INTERVAL_DIVISOR;
constexpr uint32_t AUDIO_SERVER_UID = 1041;
constexpr uint32_t DATA_MANAGE_SERVICE_UID = 3012;
constexpr uint32_t FOUNDATION_UID = 5523;
#ifdef KICK_WATCHDOG_ENABLE
constexpr uint32_t MEDIA_SERVICE_UID = 1013;
#endif
constexpr int SERVICE_WARNING = 1;
constexpr const char* SYS_KERNEL_HUNGTASK_USERLIST = "/sys/kernel/hungtask/userlist";
constexpr const char* HUNGTASK_USERLIST = "/proc/sys/hguard/user_list";
constexpr const char* ON_KICK_TIME = "on,72";
constexpr const char* ON_KICK_TIME_EXTRA = "on,10,";
constexpr const char* KICK_TIME = "kick";
constexpr const char* KICK_TIME_EXTRA = "kick,";
constexpr int KICK_PRINT_TIMES = 2;
constexpr int KICK_PRINT_COUNT = 10;
constexpr int32_t NOT_OPEN = -1;
constexpr const char* LIB_THREAD_SAMPLER_PATH = "libthread_sampler.z.so";
constexpr size_t STACK_LENGTH = 128 * 1024;
constexpr uint64_t DEFAULT_SLEEP_TIME = 2 * 1000;
constexpr uint32_t JOIN_IPC_FULL_UIDS[] = {
    AUDIO_SERVER_UID, DATA_MANAGE_SERVICE_UID,
    FOUNDATION_UID, RENDER_SERVICE_UID
};
constexpr uint64_t MIN_IPC_CHECK_INTERVAL = 10;
constexpr uint64_t MAX_IPC_CHECK_INTERVAL = 30;
constexpr uint64_t SAMPLE_STACK_MAP_SIZE = 5;
constexpr uint64_t SAMPLE_TRACE_MAP_SIZE = 1;
constexpr uint64_t KICK_WATCHDOG_INTERVAL = 30 * 1000;
constexpr int AUTO_STOP_EVENT_TYPE = 1;
constexpr int MAX_SAMPLE_STACK_TIMES = 2500; // 2.5s
constexpr int SAMPLE_INTERVAL_MIN = 50; // 50ms
constexpr int SAMPLE_INTERVAL_MAX = 500; // 500ms
constexpr int SAMPLE_COUNT_MIN = 1;
constexpr int SAMPLE_REPORT_TIMES_MIN = 1;
constexpr int SAMPLE_REPORT_TIMES_MAX = 3;
constexpr int SAMPLE_EXTRA_COUNT = 4;
constexpr int IGNORE_STARTUP_TIME_MIN = 3; // 3s
constexpr int DEFAULT_SAMPLE_VALUE = 1;
constexpr int AUTO_STOP_CHECKER_INTERVAL = 60 * 1000; // 60S
constexpr int MAX_MAIN_HANDLER_DUMP_TASK_COUNT = 100;
constexpr int CPU_FREQ_DECIMAL_BASE = 10;
constexpr unsigned int BINDER_SPACE_FULL_MIN_COUNT = 2;
constexpr unsigned int BINDER_SPACE_FULL_MAX_COUNT = 10;
constexpr unsigned int BINDER_SPACE_FULL_MIN_INTERVAL = 5;
constexpr unsigned int BINDER_SPACE_FULL_MAX_INTERVAL = 30;
const uint64_t PRIORITY_MIN = 0;
const uint64_t PRIORITY_MAX = 4;
constexpr const char* SCROLL_JANK = "SCROLL_JANK";
constexpr const char* MAIN_THREAD_JANK = "MAIN_THREAD_JANK";
constexpr const char* BUSSINESS_THREAD_JANK = "BUSSINESS_THREAD_JANK";
using InitAsyncStackFn = bool(*)(bool);
static bool g_betaVersion = OHOS::system::GetParameter("const.logsystem.versiontype", "unknown") == "beta";
}

ffrt::mutex WatchdogInner::taskIdCntMtx_;
static int32_t g_fd = NOT_OPEN;
static bool g_kickWatchdog = false;

static std::atomic_int g_scrollSampleCount {0};
static std::atomic_int g_freezeSampleCount {0};
static std::atomic_bool g_freezeTaskFinished {false};
static std::atomic_bool g_isReuseStack {false};
static std::atomic_bool g_isDumpStack {false};
static std::shared_ptr<XCollieFfrtTask> xcollieFfrtTask_ = nullptr;

SigActionType WatchdogInner::threadSamplerSigHandler_ = nullptr;
std::mutex WatchdogInner::threadSamplerSignalMutex_;
std::atomic<SigActionType> WatchdogInner::threadSamplerSigHandlerAtomic_ {nullptr};

std::atomic_bool WatchdogInner::isTestExist_ = false;

namespace {
void ThreadInfo(char *buf  __attribute__((unused)),
                size_t len  __attribute__((unused)),
                void* ucontext  __attribute__((unused)))
{
    if (ucontext == nullptr) {
        return;
    }

    auto& inner = WatchdogInner::GetInstance();
    size_t sceneLen = inner.currentSceneLen_.load(std::memory_order_acquire);
    if (sceneLen == 0 || sceneLen > inner.CURRENT_SCENE_BUF_SIZE) {
        return;
    }
    size_t copyLen = sceneLen < len ? sceneLen : len;
    auto ret = memcpy_s(buf, len, inner.currentSceneBuf_, copyLen);
    if (ret != 0) {
        return;
    }
}

void SetThreadSignalMask(int signo, bool isAddSignal, bool isBlock)
{
    sigset_t set;
    sigemptyset(&set);
    pthread_sigmask(SIG_SETMASK, nullptr, &set);
    if (isAddSignal) {
        sigaddset(&set, signo);
    } else {
        sigdelset(&set, signo);
    }
    if (isBlock) {
        pthread_sigmask(SIG_BLOCK, &set, nullptr);
    } else {
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    }
}

static const int CRASH_SIGNAL_LIST[] = {
    SIGILL, SIGABRT, SIGBUS, SIGFPE,
    SIGSEGV, SIGSTKFLT, SIGSYS, SIGTRAP
};
}

#ifdef FOUNDATION_FFRT_WATCHDOG_EARLY_INIT_ENABLE
void __attribute__ ((constructor)) setup(void)
{
    if (getuid() == FOUNDATION_UID) {
        WatchdogInner::GetInstance().InitFfrtWatchdog();
    }
}
#endif

WatchdogInner::WatchdogInner()
    : cntCallback_(0), timeCallback_(0)
{
    SetCurrentScene("thread DfxWatchdog: Current scenario is hicollie.\n");
}

void WatchdogInner::SetCurrentScene(const char* format, ...)
{
    char tempBuf[CURRENT_SCENE_BUF_SIZE] = {0};
    va_list args;
    va_start(args, format);
    int ret = vsnprintf_s(tempBuf, sizeof(tempBuf), sizeof(tempBuf) - 1, format, args);
    va_end(args);
    if (ret <= 0) {
        currentSceneLen_.store(0, std::memory_order_release);
        return;
    }
    size_t len = static_cast<size_t>(ret);
    if (memcpy_s(currentSceneBuf_, CURRENT_SCENE_BUF_SIZE, tempBuf, len) != EOK) {
        currentSceneLen_.store(0, std::memory_order_release);
        return;
    }
    currentSceneLen_.store(len, std::memory_order_release);
}

WatchdogInner::~WatchdogInner()
{
    Stop();
}

static bool IsInAppspwan()
{
    if (getuid() == 0 && GetSelfProcName().find("appspawn") != std::string::npos) {
        return true;
    }

    if (getuid() == 0 && GetSelfProcName().find("nativespawn") != std::string::npos) {
        return true;
    }

    if (getuid() == 0 && GetSelfProcName().find("hybridspawn") != std::string::npos) {
        return true;
    }

    return false;
}

void WatchdogInner::SetBundleInfo(const std::string& bundleName, const std::string& bundleVersion)
{
    std::lock_guard<std::mutex> lock(bundleMutex_);
    bundleName_ = bundleName;
    bundleVersion_ = bundleVersion;
}

void WatchdogInner::SetSystemApp(bool isSystemApp)
{
    isSystemApp_ = isSystemApp;
}

bool WatchdogInner::GetSystemApp()
{
    return isSystemApp_;
}

std::string WatchdogInner::GetBundleName()
{
    std::lock_guard<std::mutex> lock(bundleMutex_);
    return bundleName_;
}

void WatchdogInner::GetBundleInfo(std::string& bundleName, std::string& bundleVersion)
{
    std::lock_guard<std::mutex> lock(bundleMutex_);
    bundleName = bundleName_;
    bundleVersion = bundleVersion_;
}

void WatchdogInner::SetForeground(const bool& isForeground)
{
    isForeground_ = isForeground;
}

bool WatchdogInner::GetForeground()
{
    return isForeground_;
}

std::string WatchdogInner::DumpMainHandlerTaskQueue()
{
    std::shared_ptr<AppExecFwk::EventRunner> mainRunner = mainRunner_;
    if (mainRunner == nullptr) {
        mainRunner = AppExecFwk::EventRunner::GetMainEventRunner();
    }
    if (mainRunner == nullptr) {
        XCOLLIE_LOGE("Dump main handler task queue failed, main runner is nullptr.");
        return "";
    }
    std::string queueInfo = mainRunner->DumpStr(MAX_MAIN_HANDLER_DUMP_TASK_COUNT);
    XCOLLIE_LOGI("Dump main handler task queue, info size:%{public}zu.", queueInfo.size());
    return queueInfo;
}

void WatchdogInner::DumpMainEventHandler(std::string eventName, bool isScroll,
    bool appStart, std::string& stack)
{
    bool isMainThreadJank = !isScroll && !appStart && eventName == MAIN_THREAD_JANK;
    if (isMainThreadJank && jankParamsMap[KEY_ENABLE_EVENT_HANDLER_DUMP] == 1) {
        std::string queueInfo = DumpMainHandlerTaskQueue();
        if (!queueInfo.empty()) {
            stack += "\n" + queueInfo;
        }
    }
}

bool WatchdogInner::ReportMainThreadEvent(int64_t tid, std::string eventName, bool isScroll,
    bool appStart)
{
    std::string stack;
    std::string heaviestStack;
    CollectStack(stack, heaviestStack);
    DumpMainEventHandler(eventName, isScroll, appStart, stack);

    std::string path;
    int32_t pid = getprocpid();
    bool isOverLimit = false;
    if (!WriteStackToFd(pid, path, stack, eventName, isOverLimit)) {
        XCOLLIE_LOGI("MainThread WriteStackToFd Failed");
        return false;
    }
#ifdef HISYSEVENT_ENABLE
    int result = -1;
    if (appStart) {
        isScroll ? scrollSlowContent_.reportTimes-- : startSlowContent_.reportTimes--;
        result = HiSysEventWrite(HiSysEvent::Domain::FRAMEWORK, eventName,
            HiSysEvent::EventType::FAULT, "PROCESS_NAME", GetSelfProcName(),
            "STACK", stack);
        XCOLLIE_LOGI("AppStart HiSysEventWrite result=%{public}d, isScroll=%{public}d, "
            "eventName=%{public}s", result, isScroll, eventName.c_str());
        return result >= 0;
    }
    if (!isScroll) {
        std::string bundleName;
        std::string bundleVersion;
        GetBundleInfo(bundleName, bundleVersion);
        result = HiSysEventWrite(HiSysEvent::Domain::FRAMEWORK, "MAIN_THREAD_JANK",
            HiSysEvent::EventType::FAULT,
            "BUNDLE_VERSION", bundleVersion, "BUNDLE_NAME", bundleName,
            "BEGIN_TIME", stackContent_.reportBegin / MILLISEC_TO_NANOSEC,
            "END_TIME", stackContent_.reportEnd / MILLISEC_TO_NANOSEC,
            "EXTERNAL_LOG", path, "STACK", stack, "JANK_LEVEL", 0,
            "THREAD_NAME", GetSelfProcName(), "FOREGROUND", isForeground_,
            "LOG_TIME", GetTimeStamp() / MILLISEC_TO_NANOSEC,
            "APP_START_JIFFIES_TIME", GetAppStartTime(pid, tid), "HEAVIEST_STACK", heaviestStack,
            "LOG_OVER_LIMIT", isOverLimit);
    } else {
        result = HiSysEventWrite(HiSysEvent::Domain::FRAMEWORK, "SCROLL_TIMEOUT",
            HiSysEvent::EventType::FAULT, "PROCESS_NAME", GetSelfProcName(),
            "EXTERNAL_LOG", path, "LOG_OVER_LIMIT", isOverLimit);
    }

    XCOLLIE_LOGI("MainThread HiSysEventWrite result=%{public}d, isScroll=%{public}d", result, isScroll);
    return result >= 0;
#else
    XCOLLIE_LOGI("hisysevent not exists");
#endif
}

bool WatchdogInner::CheckEventTimer(int64_t currentTime, int64_t reportBegin, int64_t reportEnd, int interval)
{
    if (reportBegin == timeContent_.curBegin && reportEnd == timeContent_.curEnd) {
        return false;
    }
    int64_t intervalNanos = static_cast<int64_t>(interval) * MILLISEC_TO_NANOSEC;
    bool isTimeExpired = timeContent_.curEnd <= timeContent_.curBegin &&
        (currentTime - timeContent_.curBegin >= intervalNanos);
    bool isDurationExceeded = (timeContent_.curEnd - timeContent_.curBegin) > intervalNanos;

    return isTimeExpired || isDurationExceeded;
}

void WatchdogInner::ThreadSamplerSigHandler(int sig, siginfo_t* si, void* context)
{
    SigActionType handler = threadSamplerSigHandlerAtomic_.load(std::memory_order_acquire);
    if (handler == nullptr) {
        return;
    }
    handler(sig, si, context);
}

bool WatchdogInner::InstallThreadSamplerSignal()
{
    struct sigaction action {};
    sigfillset(&action.sa_mask);
    for (size_t i = 0; i < sizeof(CRASH_SIGNAL_LIST) / sizeof(CRASH_SIGNAL_LIST[0]); i++) {
        sigdelset(&action.sa_mask, CRASH_SIGNAL_LIST[i]);
    }
    action.sa_sigaction = WatchdogInner::ThreadSamplerSigHandler;
    action.sa_flags = SA_RESTART | SA_SIGINFO;
    if (sigaction(MUSL_SIGNAL_SAMPLE_STACK, &action, nullptr) != 0) {
        XCOLLIE_LOGE("Failed to register signal(%{public}d:%{public}d)", MUSL_SIGNAL_SAMPLE_STACK, errno);
        return false;
    }
    return true;
}

void WatchdogInner::UninstallThreadSamplerSignal()
{
    sigset_t mask;
    sigset_t oldmask;
    sigemptyset(&mask);
    sigaddset(&mask, MUSL_SIGNAL_SAMPLE_STACK);
    pthread_sigmask(SIG_BLOCK, &mask, &oldmask);
    threadSamplerSigHandlerAtomic_.store(nullptr, std::memory_order_release);
    threadSamplerSigHandler_ = nullptr;
    pthread_sigmask(SIG_SETMASK, &oldmask, nullptr);
}

bool WatchdogInner::CheckThreadSampler(bool recordSubmitterStack)
{
    XCOLLIE_LOGD("ThreadSampler 1st in ThreadSamplerTask.\n");
    if (!InitThreadSamplerFuncs()) {
        XCOLLIE_LOGE("ThreadSampler initialize failed.\n");
        return false;
    }

    if (!InstallThreadSamplerSignal()) {
        XCOLLIE_LOGE("ThreadSampler install signal failed.\n");
        return false;
    }

    int initThreadSamplerRet = threadSamplerInitFunc_(COLLECT_STACK_COUNT, (recordSubmitterStack ? 1 : 0));
    if (initThreadSamplerRet != 0) {
        XCOLLIE_LOGE("Thread sampler init failed. ret %{public}d\n", initThreadSamplerRet);
        return false;
    }
    return true;
}

bool WatchdogInner::InitThreadSamplerFuncs()
{
    #if defined(__aarch64__) || defined(__loongarch_lp64)
        threadSamplerFuncHandler_ = dlopen(LIB_THREAD_SAMPLER_PATH, RTLD_LAZY);
        if (threadSamplerFuncHandler_ == nullptr) {
            XCOLLIE_LOGE("dlopen failed, funcHandler is nullptr.\n");
            return false;
        }

        threadSamplerInitFunc_ =
            reinterpret_cast<ThreadSamplerInitFunc>(FunctionOpen(threadSamplerFuncHandler_, "ThreadSamplerInit"));
        threadSamplerSampleFunc_ =
            reinterpret_cast<ThreadSamplerSampleFunc>(FunctionOpen(threadSamplerFuncHandler_, "ThreadSamplerSample"));
        threadSamplerCollectFunc_ =
            reinterpret_cast<ThreadSamplerCollectFunc>(FunctionOpen(threadSamplerFuncHandler_, "ThreadSamplerCollect"));
        threadSamplerDeinitFunc_ =
            reinterpret_cast<ThreadSamplerDeinitFunc>(FunctionOpen(threadSamplerFuncHandler_, "ThreadSamplerDeinit"));
        threadSamplerSigHandler_ =
            reinterpret_cast<SigActionType>(FunctionOpen(threadSamplerFuncHandler_, "ThreadSamplerSigHandler"));
        threadSamplerSigHandlerAtomic_.store(threadSamplerSigHandler_, std::memory_order_release);
        threadSamplerGetResultFunc_ = reinterpret_cast<ThreadSamplerGetResultFunc>(
            FunctionOpen(threadSamplerFuncHandler_, "ThreadSamplerGetResult"));
        if (threadSamplerInitFunc_ == nullptr || threadSamplerSampleFunc_ == nullptr ||
            threadSamplerCollectFunc_ == nullptr || threadSamplerDeinitFunc_ == nullptr ||
            threadSamplerSigHandler_ == nullptr || threadSamplerGetResultFunc_ == nullptr) {
            ResetThreadSamplerFuncs();
            XCOLLIE_LOGE("ThreadSampler dlsym some function failed.\n");
            return false;
        }
        XCOLLIE_LOGI("ThreadSampler has been successfully loaded.\n");
        return true;
    #else
        return false;
    #endif
}

void WatchdogInner::ResetThreadSamplerFuncs()
{
    threadSamplerInitFunc_ = nullptr;
    threadSamplerSampleFunc_ = nullptr;
    threadSamplerCollectFunc_ = nullptr;
    threadSamplerDeinitFunc_ = nullptr;
    threadSamplerSigHandler_ = nullptr;
    threadSamplerSigHandlerAtomic_.store(nullptr, std::memory_order_release);
    threadSamplerGetResultFunc_ = nullptr;
    dlclose(threadSamplerFuncHandler_);
    threadSamplerFuncHandler_ = nullptr;
}

void WatchdogInner::UpdateTime(int64_t& reportBegin, int64_t& reportEnd,
    TimePoint& lastEndTime, const TimePoint& endTime)
{
    reportBegin = timeContent_.curBegin;
    reportEnd = timeContent_.curEnd;
    lastEndTime = endTime;
}

int32_t WatchdogInner::GetMainThreadCheckTimer()
{
    int32_t checkInterval;
    {
        std::lock_guard<std::mutex> lock(jankParamsMutex_);
        checkInterval = jankParamsMap[KEY_CHECKER_INTERVAL];
    }
    if (checkInterval > 0) {
        return checkInterval;
    }
    if (IsDeveloperOpen() ||
        (IsBetaVersion() && GetProcessNameFromProcCmdline(getpid()) == KEY_SCB_STATE)) {
        return ONE_HOUR_LIMIT;
    }
    return ONE_DAY_LIMIT;
}

bool WatchdogInner::SampleStackDetect(const TimePoint& endTime, int& reportTimes,
    int updateTimes, int ignoreTime, bool isScroll)
{
    uint64_t startUpTime = static_cast<uint64_t>(ignoreTime) * TIME_MS_TO_S;
    if (GetCurrentTickMillseconds() - watchdogStartTime_ < startUpTime) {
        XCOLLIE_LOGI("Application is in starting period.\n");
        return false;
    }
    if (!stackContent_.isStartSampleEnabled) {
        XCOLLIE_LOGI("Current sample detection task is being executed.\n");
        return false;
    }
    if (reportTimes <= 0) {
        int32_t checkTimer = isScroll ? ONE_DAY_LIMIT : GetMainThreadCheckTimer();
        auto diff = endTime - stackContent_.lastEndTime;
        int64_t intervalTime = std::chrono::duration_cast<std::chrono::milliseconds>(diff).count();
        if (intervalTime < checkTimer) {
            return false;
        }
        reportTimes = updateTimes;
        XCOLLIE_LOGI("Update the currentThread's reportTimes: %{public}d", reportTimes);
    }
    stackContent_.isStartSampleEnabled = false;
    UpdateTime(stackContent_.reportBegin, stackContent_.reportEnd, stackContent_.lastEndTime, endTime);
    return true;
}

bool WatchdogInner::AppStartSample(bool isScroll, AppStartContent& startContent)
{
    int64_t tid = getproctid();
    startContent.collectCount.store(0);
    startContent.isStartSampleEnabled = false;
    auto sampleTask = [this, tid, isScroll, &startContent]() {
        if (startContent.collectCount.load() == 0 && g_isDumpStack) {
            startContent.isFinishStartSample = true;
            return;
        }
        if ((startContent.collectCount.load() == 0 && !CheckThreadSampler(false)) ||
             threadSamplerSampleFunc_ == nullptr) {
            g_isDumpStack.store(false);
            startContent.isFinishStartSample = true;
            return;
        }
        if (startContent.collectCount.load() < startContent.targetCount) {
            g_isDumpStack.store(true);
            threadSamplerSampleFunc_();
        } else {
            std::string eventName;
            if (isScroll) {
                eventName = EVENT_APP_START_SCROLL_JANK;
            } else {
                eventName = EVENT_APP_START_JANK;
            }
            ReportMainThreadEvent(tid, eventName, isScroll, true);
            g_isDumpStack.store(false);
            startContent.isFinishStartSample = true;
            return;
        }
        startContent.collectCount.fetch_add(DEFAULT_SAMPLE_VALUE);
    };
    WatchdogTask task(APP_START_SAMPLE, sampleTask, 0, startContent.sampleInterval, false);
    std::unique_lock<std::mutex> lock(lock_);
    if (!InsertWatchdogTaskLocked(APP_START_SAMPLE, std::move(task))) {
        return false;
    }
    return true;
}

bool WatchdogInner::EnableAppStartSample(AppStartContent& startContent, int64_t durationTime, bool isScroll)
{
    if (!startContent.enableStartSample.load()) {
        return false;
    }
    if (!OHOS::FileExists(APP_START_CONFIG)) {
        startContent.enableStartSample.store(false);
        XCOLLIE_LOGD("file:%{public}s not exist, errno:%{public}d", APP_START_CONFIG, errno);
        return false;
    }
    if (!isScroll && (GetCurrentTickMillseconds() - watchdogStartTime_) >
        static_cast<uint64_t>(startContent.startUpDuration)) {
        startContent.enableStartSample.store(false);
        XCOLLIE_LOGD("CurrentThread is not in starting period. startUpDuration:%{public}" PRId64,
            startContent.startUpDuration);
        return false;
    }
    int64_t curTime = GetTimeStamp() / SEC_TO_MICROSEC;
    if (curTime - startContent.startTime > APP_START_LIMIT) {
        startContent.enableStartSample.store(false);
        XCOLLIE_LOGD("The time for detecting the slow startup of an application exceeds the limit, "
            "curTime:%{public}" PRId64, curTime);
        return false;
    }
    if (startContent.reportTimes <= 0) {
        if (!isScroll) {
            startContent.enableStartSample.store(false);
        }
        return isScroll;
    }
    if (!startContent.isStartSampleEnabled) {
        XCOLLIE_LOGD("Current app start detection task is being executed.");
        return true;
    }
    if (durationTime < startContent.threshold) {
        return false;
    }
    return AppStartSample(isScroll, startContent);
}

#if defined(__aarch64__)
bool WatchdogInner::NeedOpenAsyncStack()
{
    std::string stackSwitchRes = OHOS::system::GetParameter("persist.hiviewdfx.async_stack.switch", "enable");
    // force open async stack
    if (stackSwitchRes == "force") {
        return true;
    }
    // if not equal enable, do not open async stack
    if (stackSwitchRes != "enable") {
        return false;
    }
    // if bundle name in backlist, do not open async stack
    if (IsAsyncStackBlockBundle(bundleName_)) {
        return false;
    }
    // if debuggable hap, open async stack directly
    if (isHapDebuggable_) {
        return true;
    }
    // system release hap, do not open async stack
    if (isSystemApp_) {
        return false;
    }
    // For non-system release apps, initialize async stack.
    // Whether to collect all stacks or sample libuv stacks is decided by libasync_stack.
    return true;
}

void WatchdogInner::InitAsyncStackIfNeed()
{
    if (bundleName_.empty()) {
        return;
    }
    static std::once_flag onceFlag;
    std::call_once(onceFlag, [this] {
        XCOLLIE_LOGD("Start init Async Stack.");
        if (!NeedOpenAsyncStack()) {
            return;
        }
        static auto asyncStackLibHandle = dlopen("libasync_stack.z.so", RTLD_LAZY);
        if (asyncStackLibHandle != nullptr) {
            auto initAsyncStack = reinterpret_cast<InitAsyncStackFn>(
                dlsym(asyncStackLibHandle, "DfxInitAsyncStackWithDebug"));
            if (initAsyncStack != nullptr && initAsyncStack(isHapDebuggable_)) {
                XCOLLIE_LOGD("Init async stack successfully.");
                initAsyncStack_ = true;
            } else {
                XCOLLIE_LOGE("Init async stack failed.");
                // if dlsym libasync_stack.z.so successfully, do not need dlcose because it will be use later.
                dlclose(asyncStackLibHandle);
                asyncStackLibHandle = nullptr;
            }
        }
        XCOLLIE_LOGI("Finish init Async Stack.");
    });
}

void WatchdogInner::InitUnwindIfNeed()
{
    InitAsyncStackIfNeed();
    InitFpBacktraceAndStitch();
    InitGwpAsanUnwinderIfNeed(bundleName_);
    InitXsansUnwindIfNeed(bundleName_);
}
#endif

void WatchdogInner::InitDefaultTask()
{
    IpcCheck();
    AddKickWatchdog();
}

bool WatchdogInner::CheckSample(const TimePoint& endTime, int64_t durationTime)
{
    bool isScroll = isScroll_;
    if (!isScroll) {
        return EnableAppStartSample(startSlowContent_, durationTime, isScroll);
    }
    int scrollSampleInterval = scrollSampleInterval_.load();
    if (!EnableAppStartSample(scrollSlowContent_, durationTime, isScroll) &&
        durationTime > scrollSampleInterval && !scrollSlowContent_.enableStartSample.load()) {
        return StartScrollProfile(endTime, durationTime, scrollSampleInterval);
    }
    return false;
}

bool WatchdogInner::StartScrollProfile(const TimePoint& endTime, int64_t durationTime, int sampleInterval)
{
    bool isScroll = true;
    if (!SampleStackDetect(endTime, stackContent_.scrollTimes, SAMPLE_DEFAULT_REPORT_TIMES,
        DEFAULT_IGNORE_STARTUP_TIME, isScroll)) {
        return false;
    }
    XCOLLIE_LOGI("StartScrollProfile durationTime: %{public}" PRId64 " ms, sampleInterval: %{public}d "
        "isScroll: %{public}d.", durationTime, sampleInterval, isScroll);
    int64_t tid = getproctid();
    g_scrollSampleCount.store(0);
    auto sampleTask = [this, sampleInterval, tid, isScroll]() {
        if (g_scrollSampleCount.load() == 0 && (g_isDumpStack || !CheckThreadSampler(false))) {
            isMainThreadStackEnabled_ = true;
            return;
        }
        if (threadSamplerSampleFunc_ == nullptr) {
            isMainThreadStackEnabled_ = true;
            return;
        }
        if (g_scrollSampleCount.load() == 0) {
            g_isDumpStack.store(true);
            threadSamplerSampleFunc_();
            g_scrollSampleCount.fetch_add(DEFAULT_SAMPLE_VALUE);
        } else {
            ReportMainThreadEvent(tid, SCROLL_JANK, isScroll);
            stackContent_.scrollTimes--;
            g_isDumpStack.store(false);
            isMainThreadStackEnabled_ = true;
        }
    };
    WatchdogTask task(STACK_CHECKER, sampleTask, 0, sampleInterval, false);
    std::unique_lock<std::mutex> lock(lock_);
    InsertWatchdogTaskLocked(STACK_CHECKER, std::move(task));
    return true;
}

bool WatchdogInner::CheckSystemThread(uint32_t uid)
{
    return (GetSystemApp() || uid < MIN_APP_UID);
}

void WatchdogInner::RunSampleTask(int sampleInterval, int sampleCount, int64_t tid, int autoStopSampling)
{
    if ((stackContent_.detectorCount == 0 && stackContent_.collectCount == 0 &&
        (g_isDumpStack || !CheckThreadSampler(false))) || threadSamplerSampleFunc_ == nullptr) {
        isMainThreadStackEnabled_ = true;
        return;
    }
    if (stackContent_.collectCount > DumpStackState::DEFAULT &&
        stackContent_.collectCount < sampleCount) {
        if (autoStopSampling && !CheckEventTimer(GetTimeStamp(), stackContent_.reportBegin,
            stackContent_.reportEnd, sampleInterval)) {
            stackContent_.collectCount = sampleCount;
            return;
        }
        g_isDumpStack.store(true);
        threadSamplerSampleFunc_();
        stackContent_.collectCount++;
    } else if (stackContent_.collectCount == sampleCount) {
        g_isDumpStack.store(false);
        std::string eventName = CheckBusinessEmpty() ? MAIN_THREAD_JANK : BUSSINESS_THREAD_JANK;
        ReportMainThreadEvent(tid, eventName);
        stackContent_.reportTimes--;
        isMainThreadStackEnabled_ = true;
        return;
    } else {
        if (CheckEventTimer(GetTimeStamp(), stackContent_.reportBegin,
            stackContent_.reportEnd, sampleInterval)) {
            threadSamplerSampleFunc_();
            stackContent_.collectCount++;
        } else {
            stackContent_.detectorCount++;
        }
    }
    isMainThreadStackEnabled_ = stackContent_.detectorCount == DETECT_STACK_COUNT ? true :
        isMainThreadStackEnabled_;
}

void WatchdogInner::StartProfileMainThread(const TimePoint& endTime, int64_t durationTime, int sampleInterval)
{
    int sampleReportTimes;
    int ignoreStartupTime;
    int sampleCount;
    int autoStopSampling;
    {
        std::lock_guard<std::mutex> lock(jankParamsMutex_);
        sampleReportTimes = jankParamsMap[KEY_SAMPLE_REPORT_TIMES];
        ignoreStartupTime = jankParamsMap[KEY_IGNORE_STARTUP_TIME];
        sampleCount = jankParamsMap[KEY_SAMPLE_COUNT];
        autoStopSampling = jankParamsMap[KEY_AUTO_STOP_SAMPLING];
    }
    if ((CheckSystemThread(getuid()) && GetBundleName() != KEY_SCB_STATE) ||
        !SampleStackDetect(endTime, stackContent_.reportTimes,
        sampleReportTimes, ignoreStartupTime)) {
        return;
    }
    XCOLLIE_LOGI("StartProfileMainThread durationTime: %{public}" PRId64 " ms, sampleInterval: %{public}d.",
        durationTime, sampleInterval);
    stackContent_.detectorCount = 0;
    stackContent_.collectCount = 0;
    int64_t tid = getproctid();
    auto sampleTask = [this, sampleInterval, sampleCount, tid, autoStopSampling]() {
        RunSampleTask(sampleInterval, sampleCount, tid, autoStopSampling);
    };
    std::unique_lock<std::mutex> lock(lock_);
    InsertWatchdogTaskLocked(STACK_CHECKER, WatchdogTask(STACK_CHECKER, sampleTask, 0, sampleInterval, false));
}

std::string WatchdogInner::SaveFreezeStackToFile(int32_t pid)
{
    ResetFreezeSampleFlags();
    std::lock_guard<std::mutex> resultLock(freezeResultMutex_);
    heaviestStack_.clear();
    samplerResult_ = {0, 0, -1};
    if (!CreateDir(FREEZE_DIR)) {
        XCOLLIE_LOGE("Path to realPath failed.");
        return "";
    }
    XCOLLIE_LOGI("Start to collect stack, pid:%{public}d.", pid);
    std::string stack;
    std::string heaviestStack;
    bool collected = CollectStack(stack, heaviestStack, 0);
    if (threadSamplerGetResultFunc_ != nullptr) {
        samplerResult_ = threadSamplerGetResultFunc_();
    }
    if (!collected) {
        XCOLLIE_LOGI("Collect freeze sample stack failed.");
        return "";
    }
    heaviestStack_ = std::move(heaviestStack);
    std::string bundleName = GetBundleName();
    std::string info = "#ThreadInfos Tid: " + std::to_string(pid) + ", Name: " + bundleName + "\n";
    if (g_isReuseStack) {
        info += "The current thread is collecting the stack, which conflicts with the main thread jank event."
            " Reuse the current stack.";
    }
    info += stack;
    ClearFreezeFileIfNeed(info.size());
    std::string freezeFile = sampleFreezeInfo_.currentFile;
    bool saveRet = SaveStringToFile(FREEZE_DIR + freezeFile, info);
    sampleFreezeInfo_ = {
        .lastSaveTime = GetCurrentTickMillseconds(),
        .freezeFile = freezeFile,
    };
    XCOLLIE_LOGI("Save freeze stack to file, ret:%{public}d, logFile:%{public}s.", saveRet, freezeFile.c_str());
    if (!saveRet) {
        XCOLLIE_LOGE("Save freeze stack to file failed, ret:%{public}d, logFile:%{public}s.",
            saveRet, freezeFile.c_str());
    }
    return freezeFile;
}

void WatchdogInner::ResetFreezeSampleFlags()
{
    g_isDumpStack.store(false);
    g_isReuseStack.store(false);
    g_freezeTaskFinished.store(true);
}

bool WatchdogInner::CheckTaskValid(int duration, int interval, int& targetCount, std::string& result)
{
    {
        std::unique_lock<std::mutex> lock(lock_);
        if (IsTaskExistLocked(FREEZE_SAMPLE)) {
            XCOLLIE_LOGW("Sample freeze task already exit, skip this task.");
            result = sampleFreezeInfo_.currentFile;
            return false;
        }
    }
    if (duration <= 0 || interval <= 0) {
        XCOLLIE_LOGE("Sample freeze failed, duration=%{public}d, interval=%{public}d.",
            duration, interval);
        return false;
    }
    targetCount = duration / interval;
    if (targetCount < DEFAULT_SAMPLE_VALUE) {
        XCOLLIE_LOGE("Sample freeze failed, sampleCount=%{public}d", targetCount);
        return false;
    }
    return true;
}

void WatchdogInner::RunFreezeSampleTask(int32_t pid, int targetCount)
{
    if (g_freezeSampleCount.load() == 0 && g_isDumpStack) {
        g_isReuseStack.store(true);
    }
    if (g_isReuseStack) {
        if (!g_isDumpStack) {
            SaveFreezeStackToFile(pid);
        }
        return;
    }
    if ((g_freezeSampleCount.load() == 0 && !CheckThreadSampler(initAsyncStack_)) ||
        threadSamplerSampleFunc_ == nullptr) {
        ResetFreezeSampleFlags();
        return;
    }
    if (g_freezeSampleCount.load() < targetCount) {
        g_isDumpStack.store(true);
        threadSamplerSampleFunc_();
    } else {
        g_freezeSampleCount.fetch_add(DEFAULT_SAMPLE_VALUE);
        SaveFreezeStackToFile(pid);
    }
    g_freezeSampleCount.fetch_add(DEFAULT_SAMPLE_VALUE);
}

std::string WatchdogInner::StartSample(int duration, int interval)
{
    int targetCount = 0;
    std::string result;
    if (!CheckTaskValid(duration, interval, targetCount, result)) {
        return result;
    }
    {
        std::lock_guard<std::mutex> resultLock(freezeResultMutex_);
        heaviestStack_.clear();
        samplerResult_ = {0, 0, -1};
        sampleFreezeInfo_.freezeFile.clear();
    }
    int32_t pid = getpid();
    g_freezeSampleCount.store(0);
    auto sampleTask = [this, pid, targetCount]() { RunFreezeSampleTask(pid, targetCount); };
    WatchdogTask task(FREEZE_SAMPLE, sampleTask, 0, interval, false);
    int id = 0;
    {
        std::unique_lock<std::mutex> lock(lock_);
        id = InsertWatchdogTaskLocked(FREEZE_SAMPLE, std::move(task));
    }
    std::string file = "";
    if (id != 0) {
        file = "freeze_" + GetFormatDate() + "_" + std::to_string(pid) + ".txt";
        sampleFreezeInfo_.currentFile = file;
        XCOLLIE_LOGW("Sample freeze half file=%{public}s", file.c_str());
    }
    return file;
}

std::string WatchdogInner::StopSample(int sampleCount)
{
    if (sampleCount <= 0) {
        XCOLLIE_LOGE("Stop freeze failed, sampleCount=%{public}d", sampleCount);
        return "";
    }
    int pid = getpid();
    if (g_freezeSampleCount.load() > 0 && g_freezeSampleCount.load() <= sampleCount) {
        return SaveFreezeStackToFile(pid);
    }
    std::lock_guard<std::mutex> resultLock(freezeResultMutex_);
    uint64_t curTime = GetCurrentTickMillseconds();
    constexpr uint64_t maxResultAge = 15000;
    if (sampleFreezeInfo_.lastSaveTime == 0 || curTime < sampleFreezeInfo_.lastSaveTime ||
        curTime - sampleFreezeInfo_.lastSaveTime > maxResultAge) {
        heaviestStack_.clear();
        samplerResult_ = {0, 0, -1};
    }
    XCOLLIE_LOGW("get lastest freeze file: %{public}s, interval: %{public}" PRIu64 ".",
        sampleFreezeInfo_.freezeFile.c_str(), (curTime - sampleFreezeInfo_.lastSaveTime));
    return sampleFreezeInfo_.freezeFile;
}

SamplerResult WatchdogInner::GetSamplerResult()
{
    std::lock_guard<std::mutex> resultLock(freezeResultMutex_);
    return samplerResult_;
}

std::string WatchdogInner::GetHeaviestStack()
{
    std::lock_guard<std::mutex> resultLock(freezeResultMutex_);
    return heaviestStack_;
}

bool WatchdogInner::CollectStack(std::string& stack, std::string& heaviestStack, int treeFormat)
{
    if (threadSamplerCollectFunc_ == nullptr) {
        return false;
    }

    auto stk = std::make_unique<char[]>(STACK_LENGTH);
    auto heaviest = std::make_unique<char[]>(STACK_LENGTH);
    std::fill(stk.get(), stk.get() + STACK_LENGTH, 0);
    std::fill(heaviest.get(), heaviest.get() + STACK_LENGTH, 0);

    int collectRet = threadSamplerCollectFunc_(stk.get(), heaviest.get(), STACK_LENGTH, STACK_LENGTH, treeFormat);
    if (collectRet != 0) {
        XCOLLIE_LOGE("threadSampler collect stack failed, ret: %{public}d", collectRet);
        return false;
    }
    stack.assign(stk.get(), std::min(strlen(stk.get()), STACK_LENGTH - 1));
    heaviestStack.assign(heaviest.get(), std::min(strlen(heaviest.get()), STACK_LENGTH - 1));
    return true;
}

bool WatchdogInner::Deinit()
{
    if (threadSamplerDeinitFunc_ == nullptr) {
        return false;
    }
    UninstallThreadSamplerSignal();
    int ret = threadSamplerDeinitFunc_();
    return ret == 0;
}

void WatchdogInner::DumpTraceTask(int32_t interval)
{
    traceContent_.traceCount++;
    if (CheckEventTimer(GetTimeStamp(), traceContent_.reportBegin,
        traceContent_.reportEnd, interval)) {
        traceContent_.dumpCount++;
    }
    if (traceContent_.traceCount >= COLLECT_TRACE_MAX) {
        if (traceContent_.dumpCount >= COLLECT_TRACE_MIN) {
            CreateDir(WATCHDOG_DIR);
            appCaller_.actionId = UCollectClient::ACTION_ID_DUMP_TRACE;
            appCaller_.isBusinessJank = !CheckBusinessEmpty();
            if (xcollieFfrtTask_) {
                xcollieFfrtTask_->SubmitDumpTraceTask(appCaller_, traceCollector_);
                XCOLLIE_LOGI("success to submit dump trace");
            }
        }
        isMainThreadTraceEnabled_ = true;
    }
}

int32_t WatchdogInner::StartTraceProfile()
{
    traceCollector_ = UCollectClient::TraceCollector::Create();
    if (traceCollector_ == nullptr) {
        traceContent_.traceState = DumpStackState::DEFAULT;
        XCOLLIE_LOGE("Create traceCollector failed.");
        return -1;
    }
    GetBundleInfo(appCaller_.bundleName, appCaller_.bundleVersion);
    appCaller_.uid = static_cast<int64_t>(getuid());
    appCaller_.pid = getprocpid();
    appCaller_.threadName = GetSelfProcName();
    appCaller_.foreground = isForeground_;
    appCaller_.happenTime = GetTimeStamp() / MILLISEC_TO_NANOSEC;
    appCaller_.beginTime = traceContent_.reportBegin / MILLISEC_TO_NANOSEC;
    appCaller_.endTime = traceContent_.reportEnd / MILLISEC_TO_NANOSEC;
    appCaller_.actionId = UCollectClient::ACTION_ID_START_TRACE;
    if (!xcollieFfrtTask_) {
        xcollieFfrtTask_ = std::make_shared<XCollieFfrtTask>(XCOLLIE_TASK_MAX_CONCURRENCY_NUM);
    }
    if (!xcollieFfrtTask_) {
        XCOLLIE_LOGE("submit start trace failed.");
        return -1;
    }
    xcollieFfrtTask_->InitFfrtTask();
    xcollieFfrtTask_->SubmitStartTraceTask(appCaller_, traceCollector_);
    traceContent_.dumpCount = 0;
    traceContent_.traceCount = 0;
    auto traceTask = [this] { this->DumpTraceTask(DURATION_TIME); };
    WatchdogTask task(TRACE_CHECKER, traceTask, 0, DURATION_TIME, false);
    {
        std::unique_lock<std::mutex> lock(lock_);
        InsertWatchdogTaskLocked(TRACE_CHECKER, std::move(task));
    }
    XCOLLIE_LOGD("success to submit start trace");
    return 0;
}

void WatchdogInner::CollectTraceDetect(const TimePoint& endTime, int64_t durationTime)
{
    if (IsBetaVersion() || CheckSystemThread(getuid())) {
        return;
    }
    if (traceContent_.traceState == DumpStackState::COMPLETE) {
        auto diff = endTime - traceContent_.lastEndTime;
        int64_t intervalTime = std::chrono::duration_cast<std::chrono::milliseconds>(diff).count();
        if (intervalTime < ONE_DAY_LIMIT) {
            return;
        }
    }
    traceContent_.traceState = DumpStackState::COMPLETE;
    UpdateTime(traceContent_.reportBegin, traceContent_.reportEnd, traceContent_.lastEndTime, endTime);
    int32_t result = StartTraceProfile();
    XCOLLIE_LOGI("MainThread TraceCollector Start result: %{public}d, Duration Time: %{public}" PRId64 " ms",
        result, durationTime);
}

static TimePoint DistributeStart(const std::string& name)
{
    WatchdogInner::GetInstance().timeContent_.curBegin = GetTimeStamp();
    return std::chrono::steady_clock::now();
}

static void DistributeEnd(const std::string& name, const TimePoint& startTime)
{
    TimePoint endTime = std::chrono::steady_clock::now();
    auto duration = endTime - startTime;
    int64_t durationTime = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
#ifdef HICOLLIE_JANK_ENABLE
    WatchdogInner::GetInstance().timeContent_.curEnd = GetTimeStamp();
    if (WatchdogInner::GetInstance().CheckSample(endTime, durationTime)) {
        return;
    }
    int sampleInterval;
    int logType;
    {
        std::lock_guard<std::mutex> lock(WatchdogInner::GetInstance().jankParamsMutex_);
        sampleInterval = WatchdogInner::GetInstance().jankParamsMap[KEY_SAMPLE_INTERVAL];
        logType = WatchdogInner::GetInstance().jankParamsMap[KEY_LOG_TYPE];
    }
    if (duration > std::chrono::milliseconds(sampleInterval)) {
        switch (logType) {
            case CatchLogType::LOGTYPE_SAMPLE_STACK: {
                WatchdogInner::GetInstance().StartProfileMainThread(endTime, durationTime, sampleInterval);
                break;
            }
            case CatchLogType::LOGTYPE_COLLECT_TRACE: {
                if (duration > std::chrono::milliseconds(DUMPTRACE_TIME)) {
                    WatchdogInner::GetInstance().CollectTraceDetect(endTime, durationTime);
                }
                break;
            }
            case CatchLogType::LOGTYPE_NONE: {
                if (duration < std::chrono::milliseconds(DUMPTRACE_TIME)) {
                    WatchdogInner::GetInstance().StartProfileMainThread(endTime, durationTime, sampleInterval);
                } else {
                    WatchdogInner::GetInstance().CollectTraceDetect(endTime, durationTime);
                }
                break;
            }
            default:
                break;
        }
    }
#endif // HICOLLIE_JANK_ENABLE
    if (duration > std::chrono::milliseconds(DISTRIBUTE_TIME)) {
        XCOLLIE_LOGI("BlockMonitor event name: %{public}s, Duration Time: %{public}" PRId64 " ms",
            name.c_str(), durationTime);
    }
}

int WatchdogInner::AddThread(const std::string &name, std::shared_ptr<AppExecFwk::EventHandler> handler,
    TimeOutCallback timeOutCallback, uint64_t interval, uint32_t priority)
{
    if (name.empty() || handler == nullptr) {
        XCOLLIE_LOGE("Add thread fail, invalid args!");
        return -1;
    }

    if (IsInAppspwan()) {
        return -1;
    }

    std::string limitedName = GetLimitedSizeName(name);
    XCOLLIE_LOGI("Add thread %{public}s to watchdog.", limitedName.c_str());

    if (priority < PRIORITY_MIN || priority > PRIORITY_MAX) {
        XCOLLIE_LOGE("Add thread failed, invalid priority.");
        return -1;
    }
    auto taskPriority = static_cast<AppExecFwk::EventQueue::Priority>(priority);
    std::unique_lock<std::mutex> lock(lock_);
    if (!InsertWatchdogTaskLocked(limitedName, WatchdogTask(limitedName, handler, timeOutCallback, interval,
        taskPriority))) {
        return -1;
    }
    return 0;
}

void WatchdogInner::RunOneShotTask(const std::string& name, Task&& task, uint64_t delay)
{
    if (name.empty() || task == nullptr) {
        XCOLLIE_LOGE("Add task fail, invalid args!");
        return;
    }

    if (IsInAppspwan()) {
        return;
    }

    std::string limitedName = GetLimitedSizeName(name);
    std::unique_lock<std::mutex> lock(lock_);
    InsertWatchdogTaskLocked(limitedName, WatchdogTask(limitedName, std::move(task), delay, 0, true));
}

int64_t WatchdogInner::RunXCollieTask(const std::string& name, uint64_t timeout, XCollieCallback func,
    void *arg, unsigned int flag)
{
    if (name.empty() || timeout == 0) {
        XCOLLIE_LOGE("Add XCollieTask fail, invalid args!");
        return INVALID_ID;
    }

    if (IsInAppspwan()) {
        return INVALID_ID;
    }

    std::string limitedName = GetLimitedSizeName(name);
    std::unique_lock<std::mutex> lock(lock_);
    return InsertWatchdogTaskLocked(limitedName, WatchdogTask(limitedName, timeout, func, arg, flag));
}

void WatchdogInner::RemoveXCollieTask(int64_t id)
{
    std::priority_queue<WatchdogTask> tmpQueue;
    std::unique_lock<std::mutex> lock(lock_);
    size_t size = checkerQueue_.size();
    if (size == 0) {
        XCOLLIE_LOGE("Remove XCollieTask %{public}lld fail, empty queue!", static_cast<long long>(id));
        return;
    }
    while (!checkerQueue_.empty()) {
        const WatchdogTask& task = checkerQueue_.top();
        if (task.id != id || task.timeout == 0) {
            tmpQueue.push(task);
        }
        checkerQueue_.pop();
    }
    if (tmpQueue.size() == size) {
        XCOLLIE_LOGE("Remove XCollieTask fail, can not find timer %{public}lld, size=%{public}zu!",
            static_cast<long long>(id), size);
    }
    tmpQueue.swap(checkerQueue_);
}

void WatchdogInner::RunPeriodicalTask(const std::string& name, Task&& task, uint64_t interval, uint64_t delay)
{
    if (name.empty() || task == nullptr) {
        XCOLLIE_LOGE("Add task fail, invalid args!");
        return;
    }

    if (IsInAppspwan()) {
        return;
    }

    std::string limitedName = GetLimitedSizeName(name);
    XCOLLIE_LOGD("Add periodical task %{public}s to watchdog.", name.c_str());
    std::unique_lock<std::mutex> lock(lock_);
    InsertWatchdogTaskLocked(limitedName, WatchdogTask(limitedName, std::move(task), delay, interval, false));
}

int64_t WatchdogInner::SetTimerCountTask(const std::string &name, uint64_t timeLimit, int countLimit)
{
    if (name.empty() || timeLimit == 0 || countLimit <= 0) {
        XCOLLIE_LOGE("SetTimerCountTask fail, invalid args!");
        return INVALID_ID;
    }

    if (IsInAppspwan()) {
        return INVALID_ID;
    }
    std::string limitedName = GetLimitedSizeName(name);
    XCOLLIE_LOGD("SetTimerCountTask name : %{public}s", name.c_str());
    std::unique_lock<std::mutex> lock(lock_);
    return InsertWatchdogTaskLocked(limitedName, WatchdogTask(limitedName, timeLimit, countLimit));
}

void WatchdogInner::TriggerTimerCountTask(const std::string &name, bool bTrigger, const std::string &message)
{
    std::unique_lock<std::mutex> lock(lock_);

    if (checkerQueue_.empty()) {
        XCOLLIE_LOGE("TriggerTimerCountTask name : %{public}s fail, empty queue!", name.c_str());
        return;
    }

    bool isTaskExist = false;
    uint64_t now = GetCurrentTickMillseconds();
    std::priority_queue<WatchdogTask> tmpQueue;
    while (!checkerQueue_.empty()) {
        WatchdogTask task = checkerQueue_.top();
        if (task.name == name) {
            isTaskExist = true;
            if (bTrigger) {
                task.triggerTimes.push_back(now);
                task.message = message;
            } else {
                task.triggerTimes.clear();
            }
        }
        tmpQueue.push(task);
        checkerQueue_.pop();
    }
    tmpQueue.swap(checkerQueue_);

    if (!isTaskExist) {
        XCOLLIE_LOGE("TriggerTimerCount name : %{public}s does not exist!", name.c_str());
    }
}

bool WatchdogInner::IsTaskExistLocked(const std::string& name)
{
    return (taskNameSet_.find(name) != taskNameSet_.end());
}

bool WatchdogInner::IsExceedMaxTaskLocked()
{
    if (checkerQueue_.size() >= MAX_WATCH_NUM) {
        XCOLLIE_LOGE("Exceed max watchdog task!");
        return true;
    }

    return false;
}

int64_t WatchdogInner::InsertWatchdogTaskLocked(const std::string& name, WatchdogTask&& task)
{
    if (!task.isOneshotTask && IsTaskExistLocked(name)) {
        XCOLLIE_LOGI("Task with %{public}s already exist, failed to insert.", name.c_str());
        return 0;
    }

    if (IsExceedMaxTaskLocked()) {
        XCOLLIE_LOGE("Exceed max watchdog task, failed to insert.");
        return 0;
    }
    int64_t id = task.id;
    checkerQueue_.push(std::move(task));
    if (!task.isOneshotTask) {
        taskNameSet_.insert(name);
    }
    CreateWatchdogThreadIfNeed();
    if (task.nextTickTime < nextWeakUpTime_) {
        condition_.notify_all();
    }

    return id;
}

void WatchdogInner::StopWatchdog()
{
    Stop();
}

bool WatchdogInner::IsCallbackLimit(unsigned int flag)
{
    bool ret = false;
    time_t startTime = time(nullptr);
    if (!(flag & XCOLLIE_FLAG_LOG)) {
        return ret;
    }
    if (timeCallback_ + XCOLLIE_CALLBACK_TIMEWIN_MAX < startTime) {
        timeCallback_ = startTime;
    } else {
        if (++cntCallback_ > XCOLLIE_CALLBACK_HISTORY_MAX) {
            ret = true;
        }
    }
    return ret;
}

void IPCProxyLimitCallback(uint64_t num)
{
    XCOLLIE_LOGE("ipc proxy num %{public}" PRIu64 " exceed limit", num);
    if (getuid() >= MIN_APP_UID && IsBetaVersion()) {
        XCOLLIE_LOGI("Process is going to exit, reason: ipc proxy num exceed limit");
        _exit(0);
    }
}

void WatchdogInner::UpdateAppStartContent(const std::map<std::string, int64_t>& paramsMap,
    AppStartContent& startContent)
{
    auto getRequiredParam = [&paramsMap](const std::string& key, auto& output) -> bool {
        auto it = paramsMap.find(key);
        if (it == paramsMap.end() || it->second <= 0) {
            XCOLLIE_LOGE("Set %{public}s param error.", key.c_str());
            return false;
        }
        output = static_cast<std::remove_reference_t<decltype(output)>>(it->second);
        return true;
    };
    if (!getRequiredParam(KEY_THRESHOLD, startContent.threshold) ||
        !getRequiredParam(KEY_TRIGGER_INTERVAL, startContent.sampleInterval) ||
        !getRequiredParam(KEY_COLLECT_TIMES, startContent.targetCount) ||
        !getRequiredParam(KEY_REPORT_TIMES, startContent.reportTimes) ||
        !getRequiredParam(KEY_START_TIME, startContent.startTime)) {
        return;
    }

    auto it = paramsMap.find(KEY_STARTUP_DURATION);
    if (it != paramsMap.end() && it->second > 0) {
        startContent.startUpDuration = it->second;
    }
    startContent.enableStartSample.store(true);

    XCOLLIE_LOGW("UpdateAppStartContent threshold=%{public}" PRId64", sampleInterval=%{public}" PRId64
        ", targetCount=%{public}d, reportTimes=%{public}d, startTime=%{public}" PRId64", "
        "enableStartSample=%{public}d, startUpDuration=%{public}" PRId64".",
        startContent.threshold, startContent.sampleInterval, startContent.targetCount, startContent.reportTimes,
        startContent.startTime, startContent.enableStartSample.load(), startContent.startUpDuration);
}

void WatchdogInner::ParseAppStartParams(const std::string& line, const std::string& eventName)
{
    std::map<std::string, int64_t> keyValueMap;
    std::vector<std::string> tokensList;
    SplitStr(line, ",", tokensList, true, false);
    for (const std::string& tokens : tokensList) {
        std::string key;
        std::string value;
        if (!GetKeyValueByStr(tokens, key, value, ':') ||
            value.size() > std::to_string(INT64_MAX).length()) {
            XCOLLIE_LOGE("ParseAppStartParams failed, key:%{public}s value:%{public}s",
                key.c_str(), value.c_str());
            continue;
        }
        int64_t intValue = 0;
        if (!SafeStringToInt64(value, intValue)) {
            XCOLLIE_LOGE("ParseAppStartParams failed, key:%{public}s value:%{public}s",
                key.c_str(), value.c_str());
            continue;
        }
        keyValueMap[key] = intValue;
    }
    if (keyValueMap.size() < APP_START_PARAM_SIZE) {
        XCOLLIE_LOGE("ParseAppStartParams eventName:%{public}s keyValueMap size:%{public}zu",
            eventName.c_str(), keyValueMap.size());
        return;
    }
    if (eventName == EVENT_APP_START_SLOW) {
        UpdateAppStartContent(keyValueMap, startSlowContent_);
    } else if (eventName == EVENT_SLIDING_JANK) {
        UpdateAppStartContent(keyValueMap, scrollSlowContent_);
    }
}

void WatchdogInner::ReadAppStartConfig(const std::string& filePath)
{
    if (!OHOS::FileExists(filePath)) {
        XCOLLIE_LOGD("file:%{public}s not exist, errno:%{public}d", filePath.c_str(), errno);
        return;
    }
    std::string str;
    if (!OHOS::LoadStringFromFile(APP_START_CONFIG, str)) {
        XCOLLIE_LOGE("get content from file:%{public}s failed, errno:%{public}d", APP_START_CONFIG, errno);
        return;
    }
    std::vector<std::string> lines;
    SplitStr(str, "\n", lines, false, false);
    std::string eventName;
    for (const std::string& line : lines) {
        if (line.empty() || line.find(KEY_EVENT_NAME) == std::string::npos) {
            continue;
        }
        if (line.find(EVENT_SLIDING_JANK) != std::string::npos) {
            eventName = EVENT_SLIDING_JANK;
        } else if (line.find(EVENT_APP_START_SLOW) != std::string::npos) {
            eventName = EVENT_APP_START_SLOW;
        } else {
            continue;
        }
        ParseAppStartParams(line, eventName);
    }
}

bool WatchdogInner::ConfigureExitCatchAbort(const std::string& value, int (*setExitCatchAbort)(bool, bool))
{
    if (setExitCatchAbort != nullptr && (value == "true" || value == "false") &&
        setExitCatchAbort(value == "true", isHapDebuggable_) != 0) {
        XCOLLIE_LOGW("Failed to set exit catch abort, errno:%{public}d", errno);
        return false;
    }
    return true;
}

void WatchdogInner::CreateWatchdogThreadIfNeed()
{
    std::call_once(flag_, [this] {
        if (threadLoop_ == nullptr) {
            if (mainRunner_ == nullptr) {
                mainRunner_ = AppExecFwk::EventRunner::GetMainEventRunner();
            }
            mainRunner_->SetMainLooperWatcher(DistributeStart, DistributeEnd);
            if (getuid() >= MIN_APP_UID) {
                ReadAppStartConfig(APP_START_CONFIG);
            }
            const uint64_t limitNum = 20000;
            IPCDfx::SetIPCProxyLimit(limitNum, IPCProxyLimitCallback);
#if defined(__aarch64__)
            const char* debuggableEnv = getenv("HAP_DEBUGGABLE");
            isHapDebuggable_ = (debuggableEnv != nullptr && strcmp(debuggableEnv, "true") == 0);
#endif
            threadLoop_ = std::make_unique<std::thread>(&WatchdogInner::Start, this);
            if (getpid() == gettid()) {
                SetThreadSignalMask(SIGDUMP, true, true);
            }
            // notify faultloggerd watchdog start
            std::string signalStr = OHOS::system::GetParameter("hilog.signal.stack.on", "");
            if (DfxNotifyWatchdogThreadStart != nullptr) {
                DfxNotifyWatchdogThreadStart(signalStr.c_str());
            }
            std::string exitCatchAbort = OHOS::system::GetParameter("hilog.exit.catch.abort", "");
            (void)ConfigureExitCatchAbort(exitCatchAbort, DfxNotifySetExitCatchAbort);
            XCOLLIE_LOGD("Watchdog is running!");
        }
    });
}

#ifdef SUSPEND_CHECK_ENABLE
bool WatchdogInner::IsInSleep(const WatchdogTask& queuedTaskCheck)
{
    if (IsInAppspwan() || queuedTaskCheck.bootTimeStart <= 0 || queuedTaskCheck.monoTimeStart <= 0 ||
        queuedTaskCheck.name == KICK_WATCHDOG_TASK) {
        return false;
    }

    uint64_t bootTimeStart = 0;
    uint64_t monoTimeStart = 0;
    CalculateTimes(bootTimeStart, monoTimeStart);
    uint64_t bootTimeDetal = GetNumsDiffAbs(bootTimeStart, queuedTaskCheck.bootTimeStart);
    uint64_t monoTimeDetal = GetNumsDiffAbs(monoTimeStart, queuedTaskCheck.monoTimeStart);
    if (GetNumsDiffAbs(bootTimeDetal, monoTimeDetal) >= DEFAULT_SLEEP_TIME) {
        XCOLLIE_LOGI("Current Thread has been sleep, pid: %{public}d", getprocpid());
        return true;
    }
    return false;
}
#endif

bool WatchdogInner::CheckCurrentTaskLocked(const WatchdogTask& queuedTaskCheck)
{
    if (queuedTaskCheck.name.empty()) {
        checkerQueue_.pop();
        XCOLLIE_LOGW("queuedTask name is empty.");
    } else if (queuedTaskCheck.name == STACK_CHECKER && isMainThreadStackEnabled_) {
        checkerQueue_.pop();
        taskNameSet_.erase(STACK_CHECKER);
        if (!g_isDumpStack && !g_isReuseStack && Deinit()) {
            ResetThreadSamplerFuncs();
        }
        stackContent_.isStartSampleEnabled = true;
        isMainThreadStackEnabled_ = false;
        XCOLLIE_LOGD("Detect sample stack task complete.");
    } else if (queuedTaskCheck.name == APP_START_SAMPLE && ((startSlowContent_.isFinishStartSample) ||
        scrollSlowContent_.isFinishStartSample)) {
        checkerQueue_.pop();
        taskNameSet_.erase(APP_START_SAMPLE);
        if (!g_isDumpStack && !g_isReuseStack && Deinit()) {
            ResetThreadSamplerFuncs();
        }
        startSlowContent_.isFinishStartSample = false;
        startSlowContent_.isStartSampleEnabled = true;
        scrollSlowContent_.isFinishStartSample = false;
        scrollSlowContent_.isStartSampleEnabled = true;
        XCOLLIE_LOGD("Detect app start sample task complete.");
    } else if (queuedTaskCheck.name == TRACE_CHECKER && isMainThreadTraceEnabled_) {
        checkerQueue_.pop();
        taskNameSet_.erase(TRACE_CHECKER);
        isMainThreadTraceEnabled_ = false;
        if (traceContent_.dumpCount < COLLECT_TRACE_MIN) {
            traceContent_.traceState = DumpStackState::DEFAULT;
        }
        XCOLLIE_LOGD("Detect collect trace task complete.");
    } else if (queuedTaskCheck.name == FREEZE_SAMPLE && g_freezeTaskFinished) {
        checkerQueue_.pop();
        if (!g_isDumpStack && Deinit()) {
            ResetThreadSamplerFuncs();
        }
        taskNameSet_.erase(FREEZE_SAMPLE);
        g_isReuseStack.store(false);
        g_freezeTaskFinished.store(false);
        XCOLLIE_LOGD("Freeze collect stack task complete.");
    } else {
        return false;
    }
    return true;
}

uint64_t WatchdogInner::FetchNextTask(uint64_t now, WatchdogTask& task)
{
    if (isNeedStop_) {
        while (!checkerQueue_.empty()) {
            checkerQueue_.pop();
        }
        return DEFAULT_TIMEOUT;
    }

    if (checkerQueue_.empty()) {
        return DEFAULT_TIMEOUT;
    }

    const WatchdogTask& queuedTaskCheck = checkerQueue_.top();
    if (CheckCurrentTaskLocked(queuedTaskCheck) && checkerQueue_.empty()) {
        return DEFAULT_TIMEOUT;
    }

    const WatchdogTask& queuedTask = checkerQueue_.top();
    if (queuedTask.nextTickTime > now) {
        uint64_t leftTimeMill = queuedTask.nextTickTime - now;
        if ((queuedTask.name == KICK_WATCHDOG_TASK) && (leftTimeMill > KICK_WATCHDOG_INTERVAL) && g_kickWatchdog) {
            return KICK_WATCHDOG_INTERVAL;
        }
        if (leftTimeMill > DEFAULT_TIMEOUT) {
            static int overMaxCount = 0;
            if (++overMaxCount <= KICK_PRINT_COUNT) {
                XCOLLIE_LOGE("leftTimeMill %{public}" PRIu64 "ms exceeds max %{public}" PRIu64 "ms,"
                    "now:%{public}" PRIu64 "ms, nextTickTime:%{public}" PRIu64 "ms,"
                    "task:%{public}s, cnt:%{public}d",
                    leftTimeMill, DEFAULT_TIMEOUT, now, queuedTask.nextTickTime,
                    queuedTask.name.c_str(), overMaxCount);
            }
            return DEFAULT_TIMEOUT;
        }
        return leftTimeMill;
    }
    SetCurrentScene("thread DfxWatchdog: Current scenario is task name: %s\n", queuedTask.name.c_str());
    task = queuedTask;
    checkerQueue_.pop();
    return 0;
}

void WatchdogInner::ReInsertTaskIfNeed(WatchdogTask& task)
{
    if (task.checkInterval == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(lock_);
    if (taskNameSet_.find(task.name) == taskNameSet_.end()) {
        XCOLLIE_LOGI("sample stack task %{public}s reach max count, skip reinsert", task.name.c_str());
        return;
    }

    task.nextTickTime = task.nextTickTime + task.checkInterval;
#ifdef SUSPEND_CHECK_ENABLE
    CalculateTimes(task.bootTimeStart, task.monoTimeStart);
#endif
    checkerQueue_.push(task);
}

bool WatchdogInner::Start()
{
    if (pthread_setname_np(pthread_self(), "OS_DfxWatchdog") != 0) {
        XCOLLIE_LOGW("Failed to set threadName for watchdog, errno:%d.", errno);
    }
    SetThreadSignalMask(SIGDUMP, false, false);
    watchdogStartTime_ = GetCurrentTickMillseconds();
    XCOLLIE_LOGD("Watchdog is running in thread(%{public}d)!", getproctid());
    if (SetThreadInfoCallback != nullptr) {
        SetThreadInfoCallback(ThreadInfo);
        XCOLLIE_LOGD("Watchdog Set Thread Info Callback");
    }
    InitDefaultTask();
    while (!isNeedStop_) {
        if (__get_global_hook_flag() && __get_hook_flag()) {
            __set_hook_flag(false);
        }
#if defined(__aarch64__)
        InitUnwindIfNeed();
#endif
        uint64_t now = GetCurrentTickMillseconds();
        WatchdogTask task;
        uint64_t leftTimeMill;
        {
            std::unique_lock<std::mutex> lock(lock_);
            leftTimeMill = FetchNextTask(now, task);
            nextWeakUpTime_ = now + leftTimeMill;
        }
        if (leftTimeMill == 0) {
#ifdef SUSPEND_CHECK_ENABLE
            if (!IsInSleep(task)) {
#endif
                task.Run(now);
                SetCurrentScene("thread DfxWatchdog: Current scenario is hicollie.\n");
#ifdef SUSPEND_CHECK_ENABLE
            }
#endif
            ReInsertTaskIfNeed(task);
            continue;
        } else if (isNeedStop_) {
            break;
        } else {
            std::unique_lock<std::mutex> lock(conditionLock_);
            condition_.wait_for(lock, std::chrono::milliseconds(leftTimeMill));
        }
    }
    if (SetThreadInfoCallback != nullptr) {
        SetThreadInfoCallback(nullptr);
    }
    return true;
}

bool WatchdogInner::SendMsgToHungtask(const std::string& msg)
{
    if (g_fd == NOT_OPEN) {
        return false;
    }

    ssize_t watchdogWrite = write(g_fd, msg.c_str(), msg.size());
    if (watchdogWrite < 0 || watchdogWrite != static_cast<ssize_t>(msg.size())) {
        XCOLLIE_KLOGE("watchdog write msg failed, errno:%{public}d", errno);
        if (fdsan_close_with_tag(g_fd, LOG_DOMAIN) != 0) {
            XCOLLIE_KLOGE("watchdog fdsan failed, errno:%{public}d", errno);
        }
        g_fd = NOT_OPEN;
        return false;
    }
    static int printCount = 0;
    if (++printCount % KICK_PRINT_TIMES == 0) {
        XCOLLIE_KLOGI("Send %{public}s ok, cnt:%{public}d\n", msg.c_str(), printCount);
    }
    if (printCount == KICK_PRINT_COUNT) {
        printCount = 0;
    }
    return true;
}

bool WatchdogInner::AddIpcFull(uint64_t interval, unsigned int flag, IpcFullCallback func, void *arg)
{
    if (interval < MIN_IPC_CHECK_INTERVAL || interval > MAX_IPC_CHECK_INTERVAL) {
        XCOLLIE_KLOGE("add ipc full failed, interval is invalid");
        return false;
    }
    if (IsInAppspwan()) {
        return false;
    }

    return IpcCheck(interval, flag, func, arg, false);
}
#ifdef ASYNC_BINDER_SPACE_FULL
bool WatchdogInner::AsyncBinderSpaceFull(uint64_t interval, unsigned int count, unsigned int flag, IpcFullCallback func,
    void *arg)
{
    if (!IsBetaVersion()) {
        XCOLLIE_KLOGE("async binder space full task does not take effect in non-beta versions.");
        return false;
    }
    if (count < BINDER_SPACE_FULL_MIN_COUNT || count > BINDER_SPACE_FULL_MAX_COUNT) {
        XCOLLIE_KLOGE("async binder space full count is invalid");
        return false;
    }
    if (interval < BINDER_SPACE_FULL_MIN_INTERVAL || interval > BINDER_SPACE_FULL_MAX_INTERVAL) {
        XCOLLIE_KLOGE("async binder space full interval is invalid");
        return false;
    }
    std::unique_lock<std::mutex> lock(lock_);
    return InsertWatchdogTaskLocked(ASYNC_BINDER_SPACE_FULL_TASK, WatchdogTask(interval * TO_MILLISECOND_MULTPLE,
        count, func, arg, flag)) > 0;
}
#endif
bool WatchdogInner::IpcCheck(uint64_t interval, unsigned int flag, IpcFullCallback func, void *arg, bool defaultType)
{
    if (defaultType) {
        uint32_t uid = getuid();
        bool isJoinIpcFullUid = std::any_of(std::begin(JOIN_IPC_FULL_UIDS), std::end(JOIN_IPC_FULL_UIDS),
            [uid](const uint32_t joinIpcFullUid) { return uid == joinIpcFullUid; });
        if (!isJoinIpcFullUid && GetSelfProcName() != KEY_SCB_STATE) {
            return false;
        }
    }

    std::unique_lock<std::mutex> lock(lock_);
    bool result = InsertWatchdogTaskLocked(IPC_FULL_TASK, WatchdogTask(interval * TO_MILLISECOND_MULTPLE,
        IPC_FULL_TASK_PARAM, func, arg, flag)) > 0;
    if (result) {
        XCOLLIE_LOGD("add ipc full task success");
    } else {
        XCOLLIE_LOGE("add ipc full task falied");
    }
    return result;
}

void WatchdogInner::AddKickWatchdog()
{
    static std::string processName = GetSelfProcName();
    g_kickWatchdog = (getuid() == FOUNDATION_UID);
#ifdef KICK_WATCHDOG_ENABLE
    g_kickWatchdog = g_kickWatchdog || (getuid() == MEDIA_SERVICE_UID && processName == MEDIA_SERVICE);
#endif
    if (!g_kickWatchdog) {
        return;
    }

    static bool isHmos = false;
    auto task = [] {
        if (g_fd != NOT_OPEN) {
            SendMsgToHungtask(isHmos ? KICK_TIME_EXTRA + processName : KICK_TIME);
            return;
        };

        g_fd = open(HUNGTASK_USERLIST, O_WRONLY);
        if (g_fd < 0) {
            g_fd = open(SYS_KERNEL_HUNGTASK_USERLIST, O_WRONLY);
            if (g_fd < 0) {
                XCOLLIE_KLOGE("can't open hungtask file, errno:%{public}d", errno);
                return;
            }
            XCOLLIE_KLOGE("linux kernel");
        } else {
            XCOLLIE_KLOGE("hmos kernel");
            isHmos = true;
        }
        fdsan_exchange_owner_tag(g_fd, 0, LOG_DOMAIN);

        if (!SendMsgToHungtask(isHmos ? ON_KICK_TIME_EXTRA + processName : ON_KICK_TIME)) {
            XCOLLIE_KLOGI("kick watchdog send msg to hungtask fail");
        }
    };
    RunPeriodicalTask(KICK_WATCHDOG_TASK, std::move(task), KICK_WATCHDOG_INTERVAL, 0);
}

bool WatchdogInner::WriteStringToFile(int32_t pid, const char *str)
{
    char file[PATH_LEN] = {0};
    if (snprintf_s(file, PATH_LEN, PATH_LEN - 1, "/proc/%d/unexpected_die_catch", pid) == -1) {
        XCOLLIE_LOGE("failed to build path for %{public}d.", pid);
        return false;
    }
    FILE* fp = fopen(file, "wb");
    if (fp == nullptr) {
        XCOLLIE_LOGI("failed to open file %{public}s, errno: %{public}d", file, errno);
        return false;
    }
    bool writeResult = true;
    if (fwrite(str, sizeof(char), strlen(str), fp) != strlen(str)) {
        XCOLLIE_LOGI("failed to write file %{public}s, errno: %{public}d", file, errno);
        writeResult = false;
    }
    if (fclose(fp)) {
        XCOLLIE_LOGE("fclose is failed");
    }
    fp = nullptr;
    return writeResult;
}

void WatchdogInner::FfrtCallback(uint64_t taskId, const char *taskInfo, uint32_t delayedTaskCount)
{
    std::string faultTimeStr = "\nFault time:" + FormatTime("%Y/%m/%d-%H:%M:%S") + "\n";
    std::string description = "FfrtCallback: task(";
    description += taskInfo;
    description += ") blocked " + std::to_string(FFRT_CALLBACK_TIME / TIME_MS_TO_S) + "s";
    std::string info(taskInfo);
    if (info.find("Queue_Schedule_Timeout") != std::string::npos) {
        WatchdogInner::SendFfrtEvent({description, "SERVICE_WARNING", taskInfo, faultTimeStr, false, ""});
        description += ", report twice instead of exiting process.";
        WatchdogInner::SendFfrtEvent({description, "SERVICE_BLOCK", taskInfo, faultTimeStr, true, ""});
        IsExistProcess(description);
        return;
    }
    bool isExist = false;
    {
        std::unique_lock<ffrt::mutex> uniqueLock(taskIdCntMtx_);
        auto &map = WatchdogInner::GetInstance().taskIdCnt;
        if (map.find(taskId) != map.end()) {
            isExist = true;
        } else {
            map[taskId] = SERVICE_WARNING;
        }
    }

    if (isExist) {
        description += ", report twice instead of exiting process."; // 1s = 1000ms
        std::string sampleStackName = "ffrt_sample_stack_" + std::to_string(taskId);
        std::string sampleStack = SampleStackMap::GetInstance().GetAndRemove(sampleStackName);
        if (!WatchdogInner::GetInstance().RemoveInnerTask(sampleStackName)) {
            std::lock_guard<std::mutex> lock(WatchdogInner::GetInstance().lock_);
            WatchdogInner::GetInstance().taskNameSet_.erase(sampleStackName);
        }
        {
            std::unique_lock<ffrt::mutex> uniqueLock(taskIdCntMtx_);
            WatchdogInner::GetInstance().taskIdCnt.erase(taskId);
        }
        WatchdogInner::SendFfrtEvent({description, "SERVICE_BLOCK", taskInfo, faultTimeStr, true, sampleStack});
        IsExistProcess(description);
    } else {
        InsertFfrtSampleStackTask(taskId);
        WatchdogInner::SendFfrtEvent({description, "SERVICE_WARNING", taskInfo, faultTimeStr, true, ""});
    }
}

void WatchdogInner::IsExistProcess(std::string description)
{
    bool isTestExist = isTestExist_.load();
    if (!isTestExist) {
        WatchdogInner::KillPeerBinderProcess(description);
    }
}

void WatchdogInner::InsertFfrtSampleStackTask(uint64_t taskId)
{
    std::string sampleStackName = "ffrt_sample_stack_" + std::to_string(taskId);
    pid_t tid = getproctid();
    uint64_t sampleInterval = FFRT_CALLBACK_TIME / SAMPLE_STACK_INTERVAL_DIVISOR;
    InsertSampleStackTaskImpl(sampleStackName, tid, sampleInterval);
}

void WatchdogInner::InsertSampleStackTaskImpl(const std::string& sampleStackName, pid_t tid, uint64_t sampleInterval)
{
    std::string headerInfo = "#ThreadInfos Tid: " + std::to_string(tid) + "\n";
    auto count = std::make_shared<int>(0);
    auto task = [tid, sampleStackName, count, headerInfo] {
        std::string timePrefix = "SnapshotTime:" + FormatTimeWithUs("%Y-%m-%d-%H-%M-%S") + "\n";

        std::string stack;
        if (GetBacktraceStringByTid(stack, tid, 0, true)) {
            std::string oldStack = SampleStackMap::GetInstance().GetAndRemove(sampleStackName);
            std::string newStack = timePrefix + stack;
            if (oldStack.empty()) {
                SampleStackMap::GetInstance().Set(sampleStackName, headerInfo + newStack);
            } else {
                SampleStackMap::GetInstance().Set(sampleStackName, oldStack + "\n" + newStack);
            }
        } else {
            XCOLLIE_LOGW("sample stack failed, tid:%{public}d", tid);
        }
        if (++(*count) >= SAMPLE_STACK_MAX_COUNT) {
            std::lock_guard<std::mutex> lock(WatchdogInner::GetInstance().lock_);
            WatchdogInner::GetInstance().taskNameSet_.erase(sampleStackName);
        }
    };
    WatchdogInner::GetInstance().RunPeriodicalTask(sampleStackName, task, sampleInterval, sampleInterval);
}

void WatchdogInner::InitFfrtWatchdog()
{
    CreateWatchdogThreadIfNeed();
    ffrt_task_timeout_set_cb(FfrtCallback);
    ffrt_task_timeout_set_threshold(FFRT_CALLBACK_TIME);
}

std::string WatchdogInner::GetFfrtEventMsg(const std::string& msg)
{
    time_t curTime = time(nullptr);
    char* timeStr = ctime(&curTime);
    std::string sendMsg = std::string((timeStr == nullptr) ? "" : timeStr) + "\n" + msg + "\n";
    char* buffer = new char[FFRT_BUFFER_SIZE + 1]();
    buffer[FFRT_BUFFER_SIZE] = 0;
    ffrt_dump(DUMP_INFO_ALL, buffer, FFRT_BUFFER_SIZE);
    sendMsg += buffer;
    delete[] buffer;
    return sendMsg;
}

void WatchdogInner::SendFfrtEvent(const FfrtEventParam& param)
{
    int32_t pid = getprocpid();
    if (IsProcessDebug(pid)) {
        XCOLLIE_LOGI("heap dump or debug for %{public}d, don't report.", pid);
        return;
    }
    uint32_t gid = getgid();
    uint32_t uid = getuid();
    std::string sendMsg = GetFfrtEventMsg(param.msg);
    int32_t tid = pid;
    GetFfrtTaskTid(tid, sendMsg);
    pid_t watchdogTid = ParseTidFromInfo(std::string(param.taskInfo));
    std::string kernelStack = "\n" + GetKernelStackByTid(watchdogTid);
    sendMsg += param.faultTimeStr;
    std::string binderInfo;
    if (param.eventName == "SERVICE_WARNING") {
        std::string rawBinderInfo;
        binderInfo = GetBinderInfoString(pid, tid, rawBinderInfo);
        binderInfo = binderInfo.empty() ? rawBinderInfo : rawBinderInfo + "PROCESS_NAME:" + binderInfo;
    }
#ifdef HISYSEVENT_ENABLE
    int64_t processLifeTime = GetProcessLifeTime(pid, watchdogTid);
    int ret = HiSysEventWrite(HiSysEvent::Domain::FRAMEWORK, param.eventName, HiSysEvent::EventType::FAULT,
        "PID", pid, "TID", watchdogTid < 0 ? tid : watchdogTid, "TGID", gid, "UID", uid,
        "MODULE_NAME", param.taskInfo, "PROCESS_NAME", GetSelfProcName(),
        "MSG", sendMsg, "STACK", (param.isDumpStack ? GetProcessStacktrace() : "") + kernelStack,
        "SAMPLE_STACK", param.sampleStack, "HICOLLIE_BINDER_INFO", binderInfo, "PROCESS_LIFETIME", processLifeTime);
    if (ret == ERR_OVER_SIZE) {
        std::string stack = "";
        if (param.isDumpStack) {
            GetBacktraceStringByTid(stack, tid, 0, true);
        }
        ret = HiSysEventWrite(HiSysEvent::Domain::FRAMEWORK, param.eventName, HiSysEvent::EventType::FAULT, "PID", pid,
            "TID", watchdogTid < 0 ? tid : watchdogTid, "TGID", gid, "UID", uid, "MODULE_NAME", param.taskInfo,
            "PROCESS_NAME", GetSelfProcName(), "MSG", sendMsg, "STACK", stack + kernelStack,
            "SAMPLE_STACK", param.sampleStack, "HICOLLIE_BINDER_INFO", binderInfo,
            "PROCESS_LIFETIME", processLifeTime);
    }

    XCOLLIE_LOGI("hisysevent write result=%{public}d, send event [FRAMEWORK,%{public}s], "
        "msg=%{public}s", ret, param.eventName.c_str(), param.msg.c_str());
#else
    XCOLLIE_LOGI("hisysevent not exists");
#endif
}

void WatchdogInner::GetFfrtTaskTid(int32_t& tid, const std::string& msg)
{
    std::string queueNameFrontStr = "us. queue name [";
    size_t queueNameFrontPos = msg.find(queueNameFrontStr);
    if (queueNameFrontPos == std::string::npos) {
        return;
    }
    size_t queueNameRearPos = msg.find("], remaining tasks count=");
    size_t queueStartPos = queueNameFrontPos + queueNameFrontStr.length();
    if (queueNameRearPos == std::string::npos || queueNameRearPos <= queueStartPos) {
        return;
    }
    size_t queueNameLength = queueNameRearPos - queueStartPos;
    std::string workerTidFrontStr = " worker tid ";
    std::string taskIdFrontStr = " is running, task id ";
    std::string queueNameStr = " name " + msg.substr(queueStartPos, queueNameLength);
    size_t lineStart = 0;
    size_t lineEnd = msg.find('\n');
    while (lineEnd != std::string::npos) {
        const std::string line = msg.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        size_t workerTidFrontPos = line.find(workerTidFrontStr);
        size_t taskIdFrontPos = line.find(taskIdFrontStr);
        size_t queueNamePos = line.find(queueNameStr);
        size_t workerStartPos = workerTidFrontPos + workerTidFrontStr.length();
        if (workerTidFrontPos == std::string::npos || taskIdFrontPos == std::string::npos ||
            queueNamePos == std::string::npos || taskIdFrontPos <= workerStartPos) {
            lineEnd = msg.find('\n', lineStart);
            continue;
        }
        size_t tidLength = taskIdFrontPos - workerStartPos;
        if (tidLength < std::to_string(INT32_MAX).length()) {
            std::string tidStr = line.substr(workerStartPos, tidLength);
            if (IsNum(tidStr)) {
                tid = std::stoi(tidStr);
                return;
            }
        }
        lineEnd = msg.find('\n', lineStart);
    }
}

void WatchdogInner::LeftTimeExitProcess(const std::string &description)
{
    int32_t pid = getprocpid();
    if (IsProcessDebug(pid)) {
        XCOLLIE_LOGI("heap dump or debug for %{public}d, don't exit.", pid);
        return;
    }
    DelayBeforeExit(10); // sleep 10s for hiview dump
    bool result = WatchdogInner::WriteStringToFile(pid, "0");
    XCOLLIE_LOGE("Process is going to exit, reason:%{public}s. write to file: %{public}d.",
        description.c_str(), result);

    _exit(0);
    XCOLLIE_LOGE("Process has exited. reason:%{public}s.", description.c_str());
}

bool WatchdogInner::Stop()
{
    IPCDfx::SetIPCProxyLimit(0, nullptr);
    if (mainRunner_ != nullptr) {
        mainRunner_->SetMainLooperWatcher(nullptr, nullptr);
    }
    isNeedStop_.store(true);
    condition_.notify_all();
    if (threadLoop_ != nullptr && threadLoop_->joinable()) {
        threadLoop_->join();
        threadLoop_ = nullptr;
    }
    if (g_fd != NOT_OPEN) {
        fdsan_close_with_tag(g_fd, LOG_DOMAIN);
        g_fd = NOT_OPEN;
    }
    return true;
}

void WatchdogInner::KillPeerBinderProcess(const std::string &description)
{
    bool result = false;
    if (getuid() == FOUNDATION_UID) {
        result = KillProcessByPid(getprocpid());
    }
    if (!result) {
        WatchdogInner::LeftTimeExitProcess(description);
    }
}

bool WatchdogInner::RemoveInnerTask(const std::string& name)
{
    if (name.empty()) {
        XCOLLIE_LOGI("RemoveInnerTask fail, cname is null");
        return false;
    }
    std::priority_queue<WatchdogTask> tmpQueue;
    std::unique_lock<std::mutex> lock(lock_);
    size_t size = checkerQueue_.size();
    if (size == 0) {
        XCOLLIE_LOGE("RemoveInnerTask %{public}s fail, empty queue!", name.c_str());
        return false;
    }
    while (!checkerQueue_.empty()) {
        const WatchdogTask& task = checkerQueue_.top();
        if (task.name != name) {
            tmpQueue.push(task);
        } else {
            size_t nameSize = taskNameSet_.size();
            if (nameSize != 0 && !task.isOneshotTask) {
                taskNameSet_.erase(name);
                XCOLLIE_LOGI("RemoveInnerTask name %{public}s, remove result=%{public}d",
                    name.c_str(), nameSize > taskNameSet_.size());
            }
        }
        checkerQueue_.pop();
    }
    tmpQueue.swap(checkerQueue_);
    if (checkerQueue_.size() == size) {
        XCOLLIE_LOGE("RemoveInnerTask fail, can not find name %{public}s, size=%{public}zu!",
            name.c_str(), size);
        return false;
    }
    return true;
}

void InitBeginFunc(const char* name)
{
    std::string nameStr(name);
    TimePoint beginTime = DistributeStart(nameStr);
    std::lock_guard<std::mutex> lock(WatchdogInner::GetInstance().beginTimeMutex_);
    WatchdogInner::GetInstance().bussinessBeginTime_ = beginTime;
}

void InitEndFunc(const char* name)
{
    std::string nameStr(name);
    TimePoint startTime;
    {
        std::lock_guard<std::mutex> lock(WatchdogInner::GetInstance().beginTimeMutex_);
        startTime = WatchdogInner::GetInstance().bussinessBeginTime_;
    }
    DistributeEnd(nameStr, startTime);
}

bool WatchdogInner::CheckBusinessByTid(int64_t tid)
{
    std::lock_guard<std::mutex> lock(businessLock_);
    return buissnessThreadInfo_.find(tid) != buissnessThreadInfo_.end();
}

bool WatchdogInner::CheckBusinessEmpty()
{
    std::lock_guard<std::mutex> lock(businessLock_);
    return buissnessThreadInfo_.empty();
}

void WatchdogInner::InsertOrRemoveInfo(int64_t tid, bool isRemove)
{
    std::lock_guard<std::mutex> lock(businessLock_);
    if (isRemove) {
        buissnessThreadInfo_.erase(tid);
    } else {
        buissnessThreadInfo_.insert(tid);
    }
}

void WatchdogInner::InitMainLooperWatcher(WatchdogInnerBeginFunc* beginFunc,
    WatchdogInnerEndFunc* endFunc)
{
    int64_t tid = getproctid();
    if (beginFunc && endFunc) {
        if (CheckBusinessByTid(tid)) {
            XCOLLIE_LOGI("Tid =%{public}" PRId64 "already exits, "
                "no repeated initialization.", tid);
            return;
        }
        if (mainRunner_ != nullptr) {
            mainRunner_->SetMainLooperWatcher(nullptr, nullptr);
        }
        *beginFunc = InitBeginFunc;
        *endFunc = InitEndFunc;
        InsertOrRemoveInfo(tid);
    } else {
        if (CheckBusinessByTid(tid)) {
            XCOLLIE_LOGI("Remove already init tid=%{public}." PRId64, tid);
            mainRunner_->SetMainLooperWatcher(DistributeStart, DistributeEnd);
            InsertOrRemoveInfo(tid, true);
        }
    }
}

void WatchdogInner::SetAppDebug(bool isAppDebug)
{
    isAppDebug_ = isAppDebug;
}

bool WatchdogInner::GetAppDebug()
{
    return isAppDebug_;
}

void WatchdogInner::UpdateJankParam(SampleJankParams& params)
{
    std::string bundleName = GetBundleName();
    const auto& reportTimesMap = GetReportTimesMap();
    std::lock_guard<std::mutex> lock(jankParamsMutex_);
    jankParamsMap[KEY_LOG_TYPE] = params.logType;
    if (params.logType == CatchLogType::LOGTYPE_COLLECT_TRACE) {
        XCOLLIE_LOGI("Set thread only dump trace success.");
        return;
    }

    jankParamsMap[KEY_SAMPLE_INTERVAL] = params.sampleInterval;
    jankParamsMap[KEY_IGNORE_STARTUP_TIME] = params.ignoreStartUpTime;
    jankParamsMap[KEY_SAMPLE_COUNT] = params.sampleCount;
    jankParamsMap[KEY_AUTO_STOP_SAMPLING] = params.autoStopSampling;
    jankParamsMap[KEY_ENABLE_EVENT_HANDLER_DUMP] = params.enableEventHandlerDump;
    if (jankParamsMap[KEY_SET_TIMES_FLAG] == SET_TIMES_FLAG) {
        if (params.eventType == AUTO_STOP_EVENT_TYPE) {
            jankParamsMap[KEY_CHECKER_INTERVAL] = AUTO_STOP_CHECKER_INTERVAL;
        } else {
            auto it = reportTimesMap.find(bundleName);
            if (it != reportTimesMap.end()) {
                params.reportTimes = it->second / MINUTE_TO_SECONDS;
                jankParamsMap[KEY_CHECKER_INTERVAL] = MINUTE_TO_SECONDS * SECONDS_TO_MILLISEC;
            }
        }
        jankParamsMap[KEY_SAMPLE_REPORT_TIMES] = params.reportTimes;
        stackContent_.reportTimes = params.reportTimes;
        jankParamsMap[KEY_SET_TIMES_FLAG] = 0;
    }
    XCOLLIE_LOGI("Set thread sampler params success. logType: %{public}d, sample interval: %{public}d, "
        "ignore startUp interval: %{public}d, count: %{public}d, reportTimes: %{public}d, "
        "autoStopSampling: %{public}d, enableEventHandlerDump: %{public}d",
        params.logType, params.sampleInterval, params.ignoreStartUpTime,
        params.sampleCount, stackContent_.reportTimes, params.autoStopSampling, params.enableEventHandlerDump);
}

int WatchdogInner::ConvertStrToNum(const std::map<std::string, std::string>& paramsMap, const std::string& key,
    std::string& value, int defaultValue)
{
    value = std::to_string(defaultValue);
    auto it = paramsMap.find(key);
    if (it == paramsMap.end()) {
        if (defaultValue < 0) {
            return -1;
        }
        return defaultValue;
    }

    value = it->second;
    if (value.empty() && defaultValue >= 0) {
        return defaultValue;
    }

    int num = -1;
    if (!value.empty() && value.size() < std::to_string(INT32_MAX).length()) {
        if (IsNum(value)) {
            num = std::stoi(value);
        }
    }
    return num;
}

bool WatchdogInner::GetAutoStopSampling(const std::map<std::string, std::string>& paramsMap, int& autoStopSampling)
{
    auto it = paramsMap.find(KEY_AUTO_STOP_SAMPLING);
    std::string autoStopSamplingStr = (it != paramsMap.end()) ? it->second : "";
    if (!autoStopSamplingStr.empty() && autoStopSamplingStr != "true" && autoStopSamplingStr != "false") {
        XCOLLIE_LOGE("Set the auto_stop_sampling can only be true or false, value: %{public}s.",
            autoStopSamplingStr.c_str());
        return false;
    }
    autoStopSampling = (autoStopSamplingStr == "true") ? 1 : 0;
    return true;
}

bool WatchdogInner::GetEnableEventHandlerDump(const std::map<std::string, std::string>& paramsMap,
    int& enableEventHandlerDump)
{
    auto it = paramsMap.find(KEY_ENABLE_EVENT_HANDLER_DUMP);
    std::string enableEventHandlerDumpStr = (it != paramsMap.end()) ? it->second : "";
    if (!enableEventHandlerDumpStr.empty() && enableEventHandlerDumpStr != "true" &&
        enableEventHandlerDumpStr != "false") {
        XCOLLIE_LOGE("Set the enable_event_handler_dump can only be true or false, value: %{public}s.",
            enableEventHandlerDumpStr.c_str());
        return false;
    }
    enableEventHandlerDump = (enableEventHandlerDumpStr == "true") ? 1 : 0;
    return true;
}

bool WatchdogInner::CheckSampleParam(const std::map<std::string, std::string>& paramsMap, bool keyNeedExist)
{
    std::string value = "";
    int sampleInterval = ConvertStrToNum(paramsMap, KEY_SAMPLE_INTERVAL, value, keyNeedExist ? -1 :
        SAMPLE_DEFAULT_INTERVAL);
    if (sampleInterval < SAMPLE_INTERVAL_MIN || sampleInterval > SAMPLE_INTERVAL_MAX) {
        XCOLLIE_LOGE("Set the range of sample stack is from %{public}d to %{public}d, "
            "sampleInterval: %{public}s.", SAMPLE_INTERVAL_MIN, SAMPLE_INTERVAL_MAX, value.c_str());
        return false;
    }

    int ignoreStartUpTime = ConvertStrToNum(paramsMap, KEY_IGNORE_STARTUP_TIME, value, keyNeedExist ? -1 :
        DEFAULT_IGNORE_STARTUP_TIME);
    if (ignoreStartUpTime < IGNORE_STARTUP_TIME_MIN) {
        XCOLLIE_LOGE("Set the minimum of ignore startup interval is %{public}d s, "
            "ignoreStartUpTime: %{public}s.", IGNORE_STARTUP_TIME_MIN, value.c_str());
        return false;
    }

    int sampleCount = ConvertStrToNum(paramsMap, KEY_SAMPLE_COUNT, value, keyNeedExist ? -1 : SAMPLE_DEFAULT_COUNT);
    int maxSampleCount = MAX_SAMPLE_STACK_TIMES / sampleInterval - SAMPLE_EXTRA_COUNT;
    if (sampleCount < SAMPLE_COUNT_MIN || sampleCount > maxSampleCount) {
        XCOLLIE_LOGE("Set the range of sample count, min value: %{public}d max value: %{public}d, "
            "sampleCount: %{public}s.", SAMPLE_COUNT_MIN, maxSampleCount, value.c_str());
        return false;
    }

    int reportTimes = ConvertStrToNum(paramsMap, KEY_SAMPLE_REPORT_TIMES, value, keyNeedExist ? -1 :
        SAMPLE_DEFAULT_REPORT_TIMES);
    if (reportTimes < SAMPLE_REPORT_TIMES_MIN || reportTimes > SAMPLE_REPORT_TIMES_MAX) {
        XCOLLIE_LOGE("Set the range of sample reportTimes is from %{public}d to %{public}d, "
            "reportTimes: %{public}s", SAMPLE_REPORT_TIMES_MIN, SAMPLE_REPORT_TIMES_MAX, value.c_str());
        return false;
    }

    int autoStopSampling;
    if (!GetAutoStopSampling(paramsMap, autoStopSampling)) {
        return false;
    }

    int enableEventHandlerDump;
    if (!GetEnableEventHandlerDump(paramsMap, enableEventHandlerDump)) {
        return false;
    }

    int eventType = keyNeedExist ? 0 : AUTO_STOP_EVENT_TYPE;

    SampleJankParams params = {CatchLogType::LOGTYPE_SAMPLE_STACK, ignoreStartUpTime, sampleInterval, sampleCount,
        reportTimes, autoStopSampling, eventType, enableEventHandlerDump};
    UpdateJankParam(params);
    return true;
}

int WatchdogInner::SetEventConfig(const std::map<std::string, std::string>& paramsMap)
{
    if (paramsMap.empty()) {
        XCOLLIE_LOGE("Set the thread sampler param map is null.");
        return -1;
    }

    std::string value = "";
    int logType = ConvertStrToNum(paramsMap, KEY_LOG_TYPE, value);
    size_t size = paramsMap.size();
    switch (logType) {
        case CatchLogType::LOGTYPE_NONE:
        case CatchLogType::LOGTYPE_COLLECT_TRACE: {
            if (size != SAMPLE_TRACE_MAP_SIZE) {
                XCOLLIE_LOGE("Set the thread sampler param map size error, can only set log_type. "
                    "map size: %{public}zu", size);
                return -1;
            }
            SampleJankParams params;
            params.logType = logType;
            UpdateJankParam(params);
            break;
        }
        case CatchLogType::LOGTYPE_SAMPLE_STACK: {
            if (size != SAMPLE_STACK_MAP_SIZE) {
                XCOLLIE_LOGE("Set the thread sampler param map size error, current map size: %{public}zu", size);
                return -1;
            }
            if (!CheckSampleParam(paramsMap)) {
                return -1;
            }
            break;
        }
        default: {
            XCOLLIE_LOGE("Set the log_type can only be 0 1 2, logType: %{public}s", value.c_str());
            return -1;
        }
    }
    return 0;
}

int WatchdogInner::ConfigEventPolicy(const std::map<std::string, std::string>& paramsMap)
{
    std::string value = "";
    int logType = ConvertStrToNum(paramsMap, KEY_LOG_TYPE, value, 0);
    switch (logType) {
        case CatchLogType::LOGTYPE_NONE:
        case CatchLogType::LOGTYPE_COLLECT_TRACE: {
            SampleJankParams params;
            params.logType = logType;
            params.eventType = AUTO_STOP_EVENT_TYPE;
            if (logType == CatchLogType::LOGTYPE_NONE && !GetAutoStopSampling(paramsMap, params.autoStopSampling)) {
                return -1;
            }
            if (logType == CatchLogType::LOGTYPE_NONE &&
                !GetEnableEventHandlerDump(paramsMap, params.enableEventHandlerDump)) {
                return -1;
            }
            UpdateJankParam(params);
            break;
        }
        case CatchLogType::LOGTYPE_SAMPLE_STACK: {
            if (!CheckSampleParam(paramsMap, false)) {
                return -1;
            }
            break;
        }
        default: {
            XCOLLIE_LOGE("Set the log_type can only be 0 1 2, logType: %{public}s", value.c_str());
            return -1;
        }
    }
    return 0;
}

void WatchdogInner::SetSpecifiedProcessName(const std::string& name)
{
    specifiedProcessName_ = name;
}

std::string WatchdogInner::GetSpecifiedProcessName()
{
    return specifiedProcessName_;
}

void WatchdogInner::SetScrollState(bool isScroll)
{
    isScroll_ = isScroll;
}

void WatchdogInner::SetScrollSampleInterval(int interval)
{
    scrollSampleInterval_.store(interval);
}

int32_t WatchdogInner::GetReservedTimeForLogging()
{
    XCOLLIE_LOGD("Set reserved time, betaVersion: %{public}d", g_betaVersion);
    if (g_betaVersion) {
        reservedTime_ = BETA_RESERVED_TIME;
    }
    return reservedTime_;
}
} // end of namespace HiviewDFX
} // end of namespace OHOS
