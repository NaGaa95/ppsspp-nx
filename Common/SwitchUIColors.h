// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

#include <cstdint>

namespace SwitchUI {

constexpr uint32_t Color(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
	return r | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
}

// The launcher's and the in-game menu's.
constexpr uint32_t TILE = Color(17, 29, 49, 240);
constexpr uint32_t TILE_FOCUSED = Color(27, 44, 72);
constexpr uint32_t TILE_SELECTED = Color(41, 70, 101);
constexpr uint32_t POPUP = Color(19, 32, 54);
constexpr uint32_t INK = Color(244, 248, 252);
constexpr uint32_t SOFT = Color(180, 197, 216);
constexpr uint32_t DISABLED = Color(112, 128, 150);
constexpr uint32_t ON_INK = Color(11, 20, 34);
constexpr uint32_t ON_ACCENT = Color(4, 32, 47);
constexpr uint32_t ACCENT = Color(61, 183, 235);
constexpr uint32_t BLUE = Color(113, 201, 250);
constexpr uint32_t GREEN = Color(122, 212, 165);
constexpr uint32_t ORANGE = Color(235, 177, 108);
constexpr uint32_t VIOLET = Color(200, 174, 250);
constexpr uint32_t RED = Color(253, 161, 160);
constexpr uint32_t TILE_SWITCH = Color(76, 189, 136);
constexpr uint32_t ROW_SWITCH = Color(0, 139, 194);
constexpr uint32_t SWITCH_OFF = Color(70, 87, 112);
constexpr uint32_t GOOD = Color(120, 220, 120);
constexpr uint32_t WARNING = Color(235, 125, 115);

constexpr uint32_t StatusColor(bool ready) { return ready ? GOOD : WARNING; }

} // namespace SwitchUI
