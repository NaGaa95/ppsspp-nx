// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "Common/SwitchClocks.h"

#include <switch.h>

#if defined(__SWITCH2__)
#include "Common/nx2_platform.h"
#endif

void SwitchClocks_SetLoading(bool loading) {
	static bool current = false;
	if (loading == current) {
		return;
	}
	current = loading;
#if defined(__SWITCH2__)
	nx2SetCpuBoost(loading);
#else
	appletSetCpuBoostMode(loading ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
#endif
}

#if !defined(__SWITCH2__)
void SwitchClocks_SetHandheldGpuBoost(bool boost) {
	static constexpr u32 GPU_460 = 0x92220007;  // CPU 1020 MHz, GPU 460.8 MHz, memory 1600 MHz.
	static bool wanted = false, boosted = false;
	static u32 before = 0;
	if (boost == wanted) {
		return;
	}
	wanted = boost;
	if (boost) {
		if (R_FAILED(apmInitialize())) {
			return;
		}
		boosted = R_SUCCEEDED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &before)) &&
			R_SUCCEEDED(apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, GPU_460));
		if (!boosted) {
			apmExit();
		}
	} else if (boosted) {
		apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, before);
		apmExit();
		boosted = false;
	}
}
#endif
