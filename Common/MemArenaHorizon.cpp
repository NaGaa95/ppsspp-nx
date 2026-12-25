// Copyright (C) 2023 M4xw

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

#include "ppsspp_config.h"
#if PPSSPP_PLATFORM(SWITCH)

#include <stdio.h>
#include <array>
#include <malloc.h> // memalign
#include <errno.h>
#include <string.h>
#include <switch.h>

#include "Common/Log.h"
#include "Common/MemArena.h"

#if defined(__SWITCH2__)
#include <cstdlib>
#include <cstring>

// Switch 2: kaiHEN cannot map memory at a second address, so the build is NO_MMAP + MASKED_PSP_MEMORY. One flat,
// zeroed allocation covers the masked 1 GB PSP address space; the mirrors fold onto it through the mask (only the
// swizzled VRAM mirrors don't alias, as on PPSSPP's other no-mmap ports).
static u8 *flatBase = nullptr;
static constexpr size_t FLAT_SIZE = 0x40000000;  // MEMVIEW32_MASK + 1 (Core/MemMap.h)

size_t MemArena::roundup(size_t x) {
	return (x + 0xFFF) & ~(size_t)0xFFF;
}

bool MemArena::NeedsProbing() {
	return false;
}

bool MemArena::GrabMemSpace(size_t size) {
	return size <= FLAT_SIZE;
}

void MemArena::ReleaseSpace() {
	free(flatBase);
	flatBase = nullptr;
}

void *MemArena::CreateView(s64 offset, size_t size, void *base) {
	(void)offset;
	(void)size;
	return base;
}

void MemArena::ReleaseView(s64 offset, void *view, size_t size) {
	(void)offset;
	(void)view;
	(void)size;
}

void MemArena::ReleaseViewSpace(u8 *base) {
	(void)base;
}

u8 *MemArena::Find4GBBase() {
	if (!flatBase) {
		flatBase = (u8 *)aligned_alloc(0x10000, FLAT_SIZE);
		if (flatBase) {
			memset(flatBase, 0, FLAT_SIZE);
		}
	}
	return flatBase;
}

#elif defined(NO_MMAP)

// The Switch 2: homebrew isn't sure to have its process handle, which mapping views of the same
// memory needs. One block and masked addresses do without (MemArenaPosix.cpp has the same).

static const size_t ARENA_SIZE = 0x10000000;
static void *arena = nullptr;

size_t MemArena::roundup(size_t x) {
	return x;
}

bool MemArena::NeedsProbing() {
	return false;
}

bool MemArena::GrabMemSpace(size_t size) {
	return true;
}

void MemArena::ReleaseSpace() {
	free(arena);
	arena = nullptr;
}

void *MemArena::CreateView(s64 offset, size_t size, void *base) {
	return base;
}

void MemArena::ReleaseView(s64 offset, void *view, size_t size) {
}

void MemArena::ReleaseViewSpace(u8 *base) {
	(void)base;
}

u8 *MemArena::Find4GBBase() {
	if (!arena)
		arena = memalign(0x1000, ARENA_SIZE);
	if (!arena) {
		printf("Failed to allocate the PSP's memory\n");
		return nullptr;
	}
	memset(arena, 0, ARENA_SIZE);
	return (u8 *)arena;
}

#else


static uintptr_t memoryBase = 0;
static uintptr_t memoryCodeBase = 0;
static void *memoryAllocation = nullptr;
static uintptr_t memorySrcBase = 0;
static VirtmemReservation *memoryCodeReservation = nullptr;
static bool memoryCodeMapped = false;
static size_t memoryBackingSize = 0;

// The 64-bit Switch build maps the PSP's kernel/uncached mirrors without masking.
static constexpr size_t PSP_ADDRESS_SPACE_SIZE = 0x100000000ULL;

// The kernel maps a view with 2 MiB pages only where the view and its memory are equally aligned. RAM and VRAM are at
// multiples of 2 MiB in the PSP's address space, and in the backing 16 KiB (the scratchpad) past one.
static constexpr size_t LARGE_PAGE_SIZE = 0x200000;
static constexpr size_t SCRATCHPAD_BACKING_SIZE = 0x4000;

struct ArenaWindow {
	uintptr_t base = 0;
	VirtmemReservation *reservation = nullptr;
};
struct ArenaView {
	uintptr_t address = 0;
	size_t offset = 0, size = 0;
};
static std::array<ArenaWindow, 4> memoryWindows;
static std::array<ArenaView, 128> memoryViews;

static bool InWindow(uintptr_t address, size_t size, const ArenaWindow &window) {
	return window.base && address >= window.base && address - window.base < PSP_ADDRESS_SPACE_SIZE &&
		size <= PSP_ADDRESS_SPACE_SIZE - (address - window.base);
}

static void *ReserveVirtmem(size_t size, bool code, VirtmemReservation **reservation) {
	virtmemLock();
	void *address = code ? virtmemFindCodeMemory(size, 0x1000) : virtmemFindAslr(size, 0x1000);
	*reservation = address ? virtmemAddReservation(address, size) : nullptr;
	virtmemUnlock();
	return *reservation ? address : nullptr;
}

// A PSP address space whose base has no low 32 bits set: the JIT then keeps host pointers in registers
// (pointerify), as on Android. Twice the room is found and its aligned part taken, with guards for an access a
// little past either end.
static void *ReserveAddressSpace(VirtmemReservation **reservation) {
	static constexpr size_t GUARD = 0x1000000;
	uintptr_t base = 0;
	*reservation = nullptr;
	virtmemLock();
	if (const uintptr_t found = (uintptr_t)virtmemFindAslr(2 * PSP_ADDRESS_SPACE_SIZE + 2 * GUARD, 0x1000)) {
		base = (found + GUARD + PSP_ADDRESS_SPACE_SIZE - 1) & ~(uintptr_t)(PSP_ADDRESS_SPACE_SIZE - 1);
		*reservation = virtmemAddReservation((void *)(base - GUARD), PSP_ADDRESS_SPACE_SIZE + 2 * GUARD);
	}
	virtmemUnlock();
	return *reservation ? (void *)base : ReserveVirtmem(PSP_ADDRESS_SPACE_SIZE, false, reservation);
}

struct ProcessHandleRequest {
	Handle server;
	Handle received;
};

static void ReceiveProcessHandle(void *arg) {
	ProcessHandleRequest *req = (ProcessHandleRequest *)arg;
	void *tls = armGetTls();
	hipcMakeRequestInline(tls);
	s32 index = 0;
	if (R_SUCCEEDED(svcReplyAndReceive(&index, &req->server, 1, INVALID_HANDLE, UINT64_MAX))) {
		HipcParsedRequest request = hipcParseRequest(tls);
		if (request.meta.num_copy_handles == 1) {
			req->received = request.data.copy_handles[0];
		}
	}
	// No reply: closing the session is what lets the sender's svcSendSyncRequest() return.
	svcCloseHandle(req->server);
}

// The process-memory calls below want a real handle to our own process, and the kernel refuses
// the CUR_PROCESS_HANDLE pseudo-handle for them. hbloader passes one in, but something that starts
// the .nro without it (Ryujinx, for one) doesn't. Then get one the way hbloader does: send the
// pseudo-handle to ourselves over IPC, and the kernel hands a real one to the receiving side.
static Handle OwnProcessHandle() {
	static Handle handle = INVALID_HANDLE;
	if (handle != INVALID_HANDLE) {
		return handle;
	}
	handle = envGetOwnProcessHandle();
	if (handle != INVALID_HANDLE) {
		return handle;
	}

	Handle server, client;
	if (R_FAILED(svcCreateSession(&server, &client, 0, 0))) {
		return INVALID_HANDLE;
	}
	ProcessHandleRequest req{ server, INVALID_HANDLE };
	Thread thread;
	bool started = false;
	if (R_SUCCEEDED(threadCreate(&thread, &ReceiveProcessHandle, &req, nullptr, 0x1000, 0x20, -2))) {
		started = R_SUCCEEDED(threadStart(&thread));
		if (started) {
			hipcMakeRequestInline(armGetTls(), .num_copy_handles = 1).copy_handles[0] = CUR_PROCESS_HANDLE;
			svcSendSyncRequest(client);
			threadWaitForExit(&thread);
		}
		threadClose(&thread);
	}
	if (!started) {
		svcCloseHandle(server);
	}
	svcCloseHandle(client);
	handle = req.received;
	if (handle == INVALID_HANDLE) {
		printf("Couldn't get a handle to our own process\n");
	}
	return handle;
}

size_t MemArena::roundup(size_t x) {
	return (x + 0xFFF) & ~(size_t)0xFFF;
}

bool MemArena::NeedsProbing() {
	return false;
}

bool MemArena::GrabMemSpace(size_t size) {
	if (memorySrcBase || memoryCodeMapped || size == 0 || size > PSP_ADDRESS_SPACE_SIZE) {
		return false;
	}
	memoryBackingSize = roundup(size);
	errno = 0;
	memoryAllocation = memalign(LARGE_PAGE_SIZE, memoryBackingSize + LARGE_PAGE_SIZE);
	if (!memoryAllocation) {
		return false;
	}
	memorySrcBase = (uintptr_t)memoryAllocation + LARGE_PAGE_SIZE - SCRATCHPAD_BACKING_SIZE;
	return true;
}

static void DropReservation(VirtmemReservation *&reservation) {
	if (reservation) {
		virtmemLock();
		virtmemRemoveReservation(reservation);
		virtmemUnlock();
		reservation = nullptr;
	}
}

// The kernel refuses code memory that overlaps its heap, alias or shadow stack regions.
// virtmemFindCodeMemory() skips the first two, but not the shadow stack, which ASLR places.
// Ask for another address when the kernel turns one down.
static bool MapCodeMemory() {
	Handle process = OwnProcessHandle();
	if (process == INVALID_HANDLE) {
		return false;
	}

	Result lastResult = 0;
	for (int attempt = 0; attempt < 64; ++attempt) {
		VirtmemReservation *reservation = nullptr;
		const uintptr_t codeBase = (uintptr_t)ReserveVirtmem(memoryBackingSize, true, &reservation);
		if (!codeBase) {
			return false;
		}

		Result rc = svcMapProcessCodeMemory(process, (u64)codeBase, (u64)memorySrcBase, memoryBackingSize);
		if (R_SUCCEEDED(rc)) {
			rc = svcSetProcessMemoryPermission(process, codeBase, memoryBackingSize, Perm_Rx);
			if (R_SUCCEEDED(rc)) {
				memoryCodeBase = codeBase;
				memoryCodeReservation = reservation;
				memoryCodeMapped = true;
				return true;
			}
			if (R_FAILED(svcUnmapProcessCodeMemory(process, (u64)codeBase, (u64)memorySrcBase, memoryBackingSize))) {
				// The heap pages remain mapped by the kernel. Keep the mapping state so ReleaseSpace() won't free them.
				memoryCodeBase = codeBase;
				memoryCodeReservation = reservation;
				memoryCodeMapped = true;
				return false;
			}
		}

		lastResult = rc;
		DropReservation(reservation);
	}

	printf("Failed to map the source memory as code memory... err: %d\n", lastResult);
	return false;
}

void MemArena::ReleaseSpace() {
	for (const auto &view : memoryViews) {
		if (view.address) {
			return;
		}
	}
	if (memoryCodeMapped) {
		Result rc = svcUnmapProcessCodeMemory(OwnProcessHandle(), (u64)memoryCodeBase, (u64)memorySrcBase, memoryBackingSize);
		if (R_FAILED(rc)) {
			// The heap pages remain mapped by the kernel. Reusing them would corrupt guest memory.
			return;
		}
	}
	memoryCodeMapped = false;

	free(memoryAllocation);
	memoryAllocation = nullptr;
	memorySrcBase = 0;
	memoryBackingSize = 0;
	virtmemLock();
	for (auto &window : memoryWindows) {
		if (window.reservation) {
			virtmemRemoveReservation(window.reservation);
		}
		window = {};
	}
	if (memoryCodeReservation) {
		virtmemRemoveReservation(memoryCodeReservation);
	}
	virtmemUnlock();
	memoryCodeReservation = nullptr;
	memoryBase = 0;
	memoryCodeBase = 0;
}

void *MemArena::CreateView(s64 offset, size_t size, void *base) {
	if (!memoryCodeMapped || offset < 0 || (size_t)offset > memoryBackingSize || size > memoryBackingSize - (size_t)offset) {
		return nullptr;
	}
	bool reserved = false;
	for (const auto &window : memoryWindows) {
		reserved |= InWindow((uintptr_t)base, size, window);
	}
	ArenaView *slot = nullptr;
	for (auto &view : memoryViews) {
		if (view.address == (uintptr_t)base) {
			return nullptr;
		}
		if (!view.address) {
			slot = &view;
		}
	}
	if (!reserved || !slot) {
		return nullptr;
	}
	Result rc = svcMapProcessMemory(base, OwnProcessHandle(), (u64)(memoryCodeBase + offset), size);
	if (R_FAILED(rc)) {
		ERROR_LOG(Log::MemMap, "svcMapProcessMemory(%p, %p, 0x%zx) failed: 0x%x", (void *)base, (void *)(memoryCodeBase + offset),
				  (size_t)size, rc);
		return nullptr;
	}
	*slot = {(uintptr_t)base, (size_t)offset, size};

	return base;
}

void MemArena::ReleaseView(s64 offset, void *view, size_t size) {
	// Secondary address spaces do not retain backing offsets at the call site.
	(void)offset;
	for (auto &mapped : memoryViews) {
		if (mapped.address != (uintptr_t)view) {
			continue;
		}
		if (mapped.size != size) {
			return;
		}
		Result rc = svcUnmapProcessMemory(view, OwnProcessHandle(), (u64)(memoryCodeBase + mapped.offset), size);
		if (R_FAILED(rc)) {
			return;
		}
		mapped = {};
		return;
	}
}

void MemArena::ReleaseViewSpace(u8 *base) {
	if (!base) {
		return;
	}
	for (auto &window : memoryWindows) {
		if (window.base != (uintptr_t)base) {
			continue;
		}
		for (const auto &view : memoryViews) {
			if (view.address && InWindow(view.address, view.size, window)) {
				return;
			}
		}
		virtmemLock();
		virtmemRemoveReservation(window.reservation);
		virtmemUnlock();
		if (memoryBase == window.base) {
			memoryBase = 0;
		}
		window = {};
		return;
	}
}

u8 *MemArena::Find4GBBase() {
	if (!memorySrcBase || !memoryBackingSize) {
		return nullptr;
	}

	ArenaWindow *window = nullptr;
	for (auto &candidate : memoryWindows) {
		if (!candidate.reservation) {
			window = &candidate;
			break;
		}
	}
	if (window) {
		window->base = (uintptr_t)ReserveAddressSpace(&window->reservation);
	}
	if (!window || !window->reservation) {
		if (!memoryCodeMapped) {
			ReleaseSpace();
		}
		return nullptr;
	}
	if (!memoryBase) {
		memoryBase = window->base;
	}
	if (!memoryCodeMapped && !MapCodeMemory()) {
		ReleaseSpace();
		return nullptr;
	}

	return (u8 *)window->base;
}

#endif
#endif // PPSSPP_PLATFORM(SWITCH)
