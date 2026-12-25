// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

// The clocks the console offers games for loading: the CPU at its fastest, the GPU at its slowest.
void SwitchClocks_SetLoading(bool loading);

#if !defined(__SWITCH2__)
// Handheld, the GPU at 460.8 MHz in place of 307.2 MHz. Docked it runs at 768 MHz either way.
void SwitchClocks_SetHandheldGpuBoost(bool boost);
#endif
