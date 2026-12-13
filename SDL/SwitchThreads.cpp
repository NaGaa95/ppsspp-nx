// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "SDL/SwitchThreads.h"

#if !defined(__SWITCH2__)
#include <switch.h>
#include <sys/iosupport.h>

#include <vector>

static Mutex g_detachedLock;
static std::vector<__pthread_t *> g_detached;

static bool HasEnded(const __pthread_t *thread) {
	// libnx's __pthread_t starts with the Thread.
	return R_SUCCEEDED(svcWaitSynchronizationSingle(((const Thread *)thread)->handle, 0));
}

// libnx has no detached threads, so pthread_detach fails, and std::thread::detach throws. Keep them here until they end.
extern "C" int __syscall_thread_detach(__pthread_t *thread) {
	mutexLock(&g_detachedLock);
	for (size_t i = 0; i < g_detached.size();) {
		if (HasEnded(g_detached[i])) {
			__syscall_thread_join(g_detached[i]);
			g_detached.erase(g_detached.begin() + i);
		} else {
			i++;
		}
	}
	g_detached.push_back(thread);
	mutexUnlock(&g_detachedLock);
	return 0;
}

void SwitchThreads_JoinDetached() {
	while (true) {
		mutexLock(&g_detachedLock);
		std::vector<__pthread_t *> threads;
		threads.swap(g_detached);
		mutexUnlock(&g_detachedLock);
		if (threads.empty()) {
			return;
		}
		for (__pthread_t *thread : threads) {
			__syscall_thread_join(thread);
		}
	}
}
#else
void SwitchThreads_JoinDetached() {}
#endif
