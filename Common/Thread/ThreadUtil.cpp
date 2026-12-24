#include "ppsspp_config.h"

#if PPSSPP_PLATFORM(WINDOWS)

#include "Common/CommonWindows.h"

#define TLS_SUPPORTED

#elif defined(__ANDROID__)

#include "android/jni/app-android.h"

#define TLS_SUPPORTED

#endif

// TODO: Many other platforms also support TLS, in fact probably nearly all that we support
// these days.

#include <cstring>
#include <cstdint>

#include "Common/Log.h"
#include "Common/Thread/ThreadUtil.h"
#include "Common/Data/Encoding/Utf8.h"
#include "Common/StringUtils.h"

#if PPSSPP_PLATFORM(SWITCH)
#include <switch.h>
#endif

AttachDetachFunc g_attach;
AttachDetachFunc g_detach;

void AttachThreadToJNI() {
	if (g_attach) {
		g_attach();
	} else {
#if PPSSPP_PLATFORM(ANDROID)
		// Not relevant on other platforms.
		ERROR_LOG(Log::System, "Couldn't attach thread - g_attach not set");
#endif
	}
}

void DetachThreadFromJNI() {
	if (g_detach) {
		g_detach();
	}
}

void RegisterAttachDetach(AttachDetachFunc attach, AttachDetachFunc detach) {
	g_attach = attach;
	g_detach = detach;
}

#if PPSSPP_PLATFORM(SWITCH)
static uint32_t SwitchProcessCoreMask() {
	uint64_t coreMask = 0;
	if (R_SUCCEEDED(svcGetInfo(&coreMask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && coreMask) {
		return (uint32_t)coreMask;
	}
	return 1;
}

static int SwitchCoreAt(uint32_t mask, int index) {
	int lastCore = __builtin_ctz(mask);
	for (int core = 0; core < 32; ++core) {
		if ((mask & (1U << core)) == 0) {
			continue;
		}
		lastCore = core;
		if (index-- == 0) {
			return core;
		}
	}
	return lastCore;
}

static uint32_t SwitchThreeCoreMask(uint32_t processMask) {
	uint32_t mask = 0;
	for (int core = 0; core < 32 && __builtin_popcount(mask) < 3; ++core) {
		if (processMask & (1U << core)) {
			mask |= 1U << core;
		}
	}
	return mask;
}

#if defined(__SWITCH2__)
// The lowest priority the process may use: kaiHEN's host title refuses the Switch's 63.
static int SwitchLowestPriority() {
	static const int lowest = [] {
		uint64_t mask = 0;
		if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_PriorityMask, CUR_PROCESS_HANDLE, 0)) && mask)
			return 63 - __builtin_clzll(mask);
		return 63;
	}();
	return lowest;
}
#endif
#endif

void SetCurrentThreadAffinity(ThreadAffinityRole role) {
#if PPSSPP_PLATFORM(SWITCH)
#if defined(__SWITCH2__)
	// Switch 2: emulation, rendering, shader compilation and audio/events get a core each; the rest share the others.
	const uint32_t processMask = SwitchProcessCoreMask();
	const int emulationCore = SwitchCoreAt(processMask, 0);
	const int renderCore = SwitchCoreAt(processMask, 1);
	const int shaderCore = SwitchCoreAt(processMask, 2);
	const int audioCore = SwitchCoreAt(processMask, 3);
	uint32_t workerMask = processMask & ~((1U << emulationCore) | (1U << renderCore) | (1U << shaderCore) | (1U << audioCore));
	if (!workerMask) {
		workerMask = 1U << shaderCore;
	}
	const int workerCore = __builtin_ctz(workerMask);
#else
	const uint32_t processMask = SwitchThreeCoreMask(SwitchProcessCoreMask());
	const int emulationCore = SwitchCoreAt(processMask, 0);
	const int renderCore = SwitchCoreAt(processMask, 1);
	const int workerCore = SwitchCoreAt(processMask, 2);
	const int shaderCore = workerCore, audioCore = workerCore;
	const uint32_t workerMask = 1U << workerCore;
#endif

	int idealCore = -1;
	uint32_t affinityMask = processMask;
	int priority = -1;

	switch (role) {
	case ThreadAffinityRole::PROCESS:
		break;
	case ThreadAffinityRole::EVENT:
		idealCore = audioCore;
		affinityMask = 1U << audioCore;
		priority = 47;
		break;
	case ThreadAffinityRole::EMULATION:
		idealCore = emulationCore;
		affinityMask = 1U << emulationCore;
		break;
	case ThreadAffinityRole::RENDER:
		idealCore = renderCore;
		affinityMask = 1U << renderCore;
		break;
	case ThreadAffinityRole::SHADER_COMPILER:
		idealCore = shaderCore;
		affinityMask = 1U << shaderCore;
		break;
	case ThreadAffinityRole::PRESENT:
		idealCore = renderCore;
		affinityMask = 1U << renderCore;
		priority = 45;
		break;
	case ThreadAffinityRole::AUDIO:
		idealCore = audioCore;
		affinityMask = 1U << audioCore;
		priority = 40;
		break;
	case ThreadAffinityRole::COMPUTE:
	case ThreadAffinityRole::IO:
	case ThreadAffinityRole::BACKGROUND:
		idealCore = workerCore;
		affinityMask = workerMask;
		priority = 63;
		break;
	case ThreadAffinityRole::RENDER_CORE_COMPUTE:
		idealCore = renderCore;
		affinityMask = 1U << renderCore;
		priority = 63;
		break;
	}

	if (!affinityMask) {
		affinityMask = processMask;
		idealCore = -1;
	}
	if (R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, idealCore, affinityMask))) {
		svcSetThreadCoreMask(CUR_THREAD_HANDLE, -1, processMask);
		return;
	}
	if (priority >= 0) {
#if defined(__SWITCH2__)
		priority = priority > SwitchLowestPriority() ? SwitchLowestPriority() : priority;
#endif
		svcSetThreadPriority(CUR_THREAD_HANDLE, priority);
	}
#else
	(void)role;
#endif
}

void SetCurrentThreadToProcessAffinity() {
	SetCurrentThreadAffinity(ThreadAffinityRole::PROCESS);
}

#if (PPSSPP_PLATFORM(ANDROID) || PPSSPP_PLATFORM(LINUX)) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#if !PPSSPP_PLATFORM(WINDOWS)
#include <pthread.h>
#include <sys/types.h>
#include <unistd.h>
#if !PPSSPP_PLATFORM(SWITCH)
#include <sys/syscall.h>
#endif // !PPSSPP_PLATFORM(SWITCH)
#endif

#if defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <pthread_np.h>
#elif defined(__NetBSD__)
#include <lwp.h>
#endif

#ifdef TLS_SUPPORTED
static thread_local const char *curThreadName;
// A copy, since callers may pass a temporary.
static thread_local char curThreadNameBuf[64];
#endif

#ifdef __MINGW32__
#include <pshpack8.h>
typedef struct {
	DWORD dwType;
	LPCSTR szName;
	DWORD dwThreadID;
	DWORD dwFlags;
} THREADNAME_INFO;
#include <poppack.h>

static EXCEPTION_DISPOSITION NTAPI ignore_handler(EXCEPTION_RECORD *rec,
                                                  void *frame, CONTEXT *ctx,
                                                  void *disp)
{
	return ExceptionContinueExecution;
}
#endif

#if PPSSPP_PLATFORM(WINDOWS) && !PPSSPP_PLATFORM(UWP)
typedef HRESULT (WINAPI *TSetThreadDescription)(HANDLE, PCWSTR);

static TSetThreadDescription g_pSetThreadDescription = nullptr;
static bool g_failedToFindSetThreadDescription = false;

static void InitializeSetThreadDescription() {
	if (g_pSetThreadDescription != nullptr || g_failedToFindSetThreadDescription) {
		return;
	}

	HMODULE hKernel32 = GetModuleHandle(L"kernelbase.dll");
	if (hKernel32 == nullptr) {
		// Failed to find the function. Windows version too old, most likely.
		g_failedToFindSetThreadDescription = true;
		return;
	}
	g_pSetThreadDescription = reinterpret_cast<TSetThreadDescription>(GetProcAddress(hKernel32, "SetThreadDescription"));
	if (g_pSetThreadDescription == nullptr) {
		g_failedToFindSetThreadDescription = true;
		return;
	}
}

void SetCurrentThreadNameThroughException(const char *threadName);
#endif

const char *GetCurrentThreadName() {
#ifdef TLS_SUPPORTED
	return curThreadName;
#else
	return "";
#endif
}

void SetCurrentThreadName(const char *threadName) {
#if PPSSPP_PLATFORM(WINDOWS) && !PPSSPP_PLATFORM(UWP)
	InitializeSetThreadDescription();
	if (g_pSetThreadDescription) {
		// Use the modern API
		wchar_t buffer[256];
		ConvertUTF8ToWString(buffer, ARRAY_SIZE(buffer), threadName);
		g_pSetThreadDescription(GetCurrentThread(), buffer);
	} else {
		// Use the old exception hack.
		SetCurrentThreadNameThroughException(threadName);
	}
#elif PPSSPP_PLATFORM(WINDOWS)
	wchar_t buffer[256];
	ConvertUTF8ToWString(buffer, ARRAY_SIZE(buffer), threadName);
	SetThreadDescription(GetCurrentThread(), buffer);
#elif PPSSPP_PLATFORM(ANDROID) || PPSSPP_PLATFORM(LINUX)
	pthread_setname_np(pthread_self(), threadName);
#elif defined(__APPLE__)
	pthread_setname_np(threadName);
#elif defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
	pthread_set_name_np(pthread_self(), threadName);
#elif defined(__NetBSD__)
	pthread_setname_np(pthread_self(), "%s", (void*)threadName);
#endif

	// Set the locally known threadname using a thread local variable.
#ifdef TLS_SUPPORTED
	truncate_cpy(curThreadNameBuf, threadName);
	curThreadName = curThreadNameBuf;
#endif
}

#if PPSSPP_PLATFORM(WINDOWS)

void SetCurrentThreadNameThroughException(const char *threadName) {
	// Set the debugger-visible threadname through an unholy magic hack
	static const DWORD MS_VC_EXCEPTION = 0x406D1388;

#if defined(__MINGW32__)
	// Thread information for VS compatible debugger. -1 sets current thread.
	THREADNAME_INFO ti;
	ti.dwType = 0x1000;
	ti.szName = threadName;
	ti.dwThreadID = -1;

	// Push an exception handler to ignore all following exceptions
	NT_TIB *tib = ((NT_TIB*)NtCurrentTeb());
	EXCEPTION_REGISTRATION_RECORD rec;
	rec.Next = tib->ExceptionList;
	rec.Handler = ignore_handler;
	tib->ExceptionList = &rec;

	// Visual Studio and compatible debuggers receive thread names from the
	// program through a specially crafted exception
	RaiseException(MS_VC_EXCEPTION, 0, sizeof(ti) / sizeof(ULONG_PTR),
	               (ULONG_PTR*)&ti);

	// Pop exception handler
	tib->ExceptionList = tib->ExceptionList->Next;
#else
#pragma pack(push,8)
	struct THREADNAME_INFO {
		DWORD dwType; // must be 0x1000
		LPCSTR szName; // pointer to name (in user addr space)
		DWORD dwThreadID; // thread ID (-1=caller thread)
		DWORD dwFlags; // reserved for future use, must be zero
	} info;
#pragma pack(pop)

	info.dwType = 0x1000;
	info.szName = threadName;
	info.dwThreadID = -1; //dwThreadID;
	info.dwFlags = 0;

	__try
	{
		RaiseException(MS_VC_EXCEPTION, 0, sizeof(info)/sizeof(ULONG_PTR), (ULONG_PTR*)&info);
	}
	__except(EXCEPTION_CONTINUE_EXECUTION)
	{}
#endif
}
#endif

void AssertCurrentThreadName(const char *threadName) {
#ifdef TLS_SUPPORTED
	if (curThreadName && strcmp(curThreadName, threadName) != 0) {
		ERROR_LOG(Log::System, "Thread name assert failed: Expected %s, was %s", threadName, curThreadName);
		_dbg_assert_msg_(false, "Thread name assert failed: Expected %s, was %s", threadName, curThreadName);
	}
#endif
}

int GetCurrentThreadIdForDebug() {
#if __LIBRETRO__ || PPSSPP_PLATFORM(SWITCH)
	// Not sure why gettid() would not be available, but it isn't.
	// The return value of this function is only used in unit tests anyway...
	return 1;
#elif PPSSPP_PLATFORM(WINDOWS)
	return (int)GetCurrentThreadId();
#elif PPSSPP_PLATFORM(MAC) || PPSSPP_PLATFORM(IOS)
	uint64_t tid = 0;
	pthread_threadid_np(NULL, &tid);
	return (int)tid;
#elif PPSSPP_PLATFORM(ANDROID) || PPSSPP_PLATFORM(LINUX)
	// See issue 14545
	return (int)syscall(__NR_gettid);
	// return (int)gettid();
#elif defined(__DragonFly__) || defined(__FreeBSD__)
	return pthread_getthreadid_np();
#elif defined(__NetBSD__)
	return _lwp_self();
#elif defined(__OpenBSD__)
	return getthrid();
#else
	return 1;
#endif
}
