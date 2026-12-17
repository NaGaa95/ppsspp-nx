// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License, version 2 or later.

#pragma once

#include <atomic>
#include <cstdint>
#include <string>

// Common/GPU/Vulkan/SwitchLSFG.h
const char *SwitchLSFG_DllPath();

namespace Deko3DLSFG {

struct PreparedShaders {
	std::string directory;
	std::string error;
	bool cancelled = false;
	bool usedFp16 = false;
	bool cacheHit = false;
	uint32_t readHashMs = 0;
	uint32_t prepareMs = 0;
};

PreparedShaders PrepareShaders(bool performance, bool requestFp16, const std::atomic<bool> &cancel,
							   const std::string &dll = SwitchLSFG_DllPath(),
#if defined(__SWITCH2__)
							   const std::string &cacheRoot = "/switch/ppsspp-nx/cache/drako3d/lsfg-1");
#else
							   const std::string &cacheRoot = "/switch/ppsspp-nx/cache/deko3d/lsfg-1");
#endif

} // namespace Deko3DLSFG
