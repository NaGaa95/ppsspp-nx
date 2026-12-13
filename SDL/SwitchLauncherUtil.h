// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace SwitchLauncher {

struct MenuRowsLayout {
	int top, height, visible;
};

inline MenuRowsLayout LayoutMenuRows(int count, int top, int bottom, int gap, bool fit) {
	const int available = std::max(1, bottom - top - gap);
	const int height = fit ? std::clamp(available / std::max(1, count), 32, 44) : 44;
	const int visible = std::min(count, std::max(1, available / height));
	return {top + (fit ? std::max(0, (available - visible * height) / 2) : 0), height, visible};
}

inline int ArtworkUploadRows(int width, int height, int nextRow, size_t budget) {
	if (width <= 0 || height <= 0 || nextRow < 0 || nextRow >= height) {
		return 0;
	}
	const size_t rows = std::max<size_t>(1, budget / ((size_t)width * 4));
	return (int)std::min<size_t>(height - nextRow, rows);
}

inline std::string NormalizeLibraryPath(std::string path) {
	std::replace(path.begin(), path.end(), '\\', '/');
	for (char &c : path) {
		if (c >= 'A' && c <= 'Z') {
			c += 'a' - 'A';
		}
	}
	if (path.rfind("sdmc:/", 0) == 0) {
		path.erase(0, 5);
	}
	while (path.size() > 1 && path.back() == '/') {
		path.pop_back();
	}
	constexpr std::string_view eboot = "/eboot.pbp";
	if (path.size() > eboot.size() && path.compare(path.size() - eboot.size(), eboot.size(), eboot) == 0) {
		path.resize(path.size() - eboot.size());
	}
	return path;
}

inline int LibraryPage(int selection, int direction, int columns, int rows, int count, bool recent) {
	if (count <= 0) {
		return 0;
	}
	selection = std::clamp(selection, 0, count - 1);
	if (recent) {
		return std::clamp(selection + direction * columns, 0, count - 1);
	}
	const int perPage = columns * rows;
	const int page = std::clamp(selection / perPage + direction, 0, (count - 1) / perPage);
	return std::min(page * perPage + selection % perPage, count - 1);
}

inline int LibraryMove(int selection, int direction, int columns, int rows, int count) {
	if (count <= 0 || columns <= 0 || rows <= 0) {
		return 0;
	}
	selection = std::clamp(selection, 0, count - 1);
	if (std::abs(direction) == 1) {
		return std::clamp(selection + direction, 0, count - 1);
	}
	const int pageStart = selection / (columns * rows) * columns * rows;
	const int pageEnd = std::min(pageStart + columns * rows, count);
	const int next = selection + (direction > 0 ? columns : -columns);
	return !direction || next < pageStart || next >= pageEnd ? selection : next;
}

// The PSP's ICON0.PNG is 144x80.
constexpr float ICON_ASPECT = 80.f / 144.f;

struct LibraryCell {
	int row = 0;
	float x = 0, y = 0, width = 0, height = 0;
};

struct LibraryGrid {
	std::vector<LibraryCell> cells;
	int rowCount = 0;
};

// Every card of the grid has the same height, so wide icons and box art line up. `columns` wide icons fit
// side by side. Box art is narrower, so more of it does.
inline LibraryGrid LayoutLibraryGrid(const std::vector<bool> &wide, int columns, int rows, float titleHeight) {
	constexpr float left = 40, top = 84, areaWidth = 1200, areaHeight = 588, columnGap = 24, rowGap = 14;
	const int count = (int)wide.size();
	LibraryGrid grid;
	if (!count || columns <= 0 || rows <= 0) {
		return grid;
	}
	const bool anyWide = std::find(wide.begin(), wide.end(), true) != wide.end();
	float height = (areaHeight - (rows - 1) * rowGap) / rows - titleHeight;
	if (anyWide) {
		height = std::min(height, (areaWidth - (columns - 1) * columnGap) / columns * ICON_ASPECT);
	}
	height = std::floor(height);
	const float iconWidth = std::floor(height / ICON_ASPECT), coverWidth = std::floor(height * 2 / 3);
	const float rowWidth = anyWide ? columns * iconWidth + (columns - 1) * columnGap : areaWidth;
	const float rowLeft = left + (areaWidth - rowWidth) / 2;
	float spread = 0;
	for (int first = 0; first < count; ++grid.rowCount) {
		int last = first;
		float used = 0;
		for (; last < count; ++last) {
			const float next = used + (last > first ? columnGap : 0) + (wide[last] ? iconWidth : coverWidth);
			if (last > first && next > rowWidth) {
				break;
			}
			used = next;
		}
		// Spread what is left over a full row between its cards, unless that would pull them apart.
		// The last row keeps the spacing of the one above.
		const float room = last - first > 1 ? (rowWidth - used) / (last - first - 1) : 0;
		spread = last == count ? std::min(spread, room) : room <= 14 ? room : 0;
		float x = rowLeft;
		for (; first < last; ++first) {
			const float width = wide[first] ? iconWidth : coverWidth;
			grid.cells.push_back({grid.rowCount, x, 0, width, height});
			x += width + columnGap + spread;
		}
	}
	const float pitch = height + titleHeight + rowGap;
	const float y = top + (areaHeight + rowGap - std::min(rows, grid.rowCount) * pitch) / 2;
	for (LibraryCell &cell : grid.cells) {
		cell.y = y + cell.row % rows * pitch;
	}
	return grid;
}

inline bool TriggerPressed(int value, bool &previous) {
	const bool pressed = value > 18000;
	const bool rising = pressed && !previous;
	previous = pressed;
	return rising;
}

// A fixed repeat rate with hysteresis; axis event frequency never changes it.
class StickNavigation {
public:
	void Axis(bool horizontal, int value) { (horizontal ? x_ : y_) = value; }
	void Reset() { x_ = y_ = direction_ = 0; }
	int Next(uint64_t now, bool horizontal) {
		const bool useX = horizontal && std::abs(x_) > std::abs(y_);
		const int value = useX ? x_ : y_;
		const int candidate = (value > 0 ? 1 : -1) * (useX ? 1 : 2);
		const int threshold = candidate == direction_ ? 11000 : 22000;
		const int direction = std::abs(value) > threshold ? candidate : 0;
		if (direction != direction_) {
			direction_ = direction;
			next_ = now + 400;
			return direction;
		}
		if (direction && now >= next_) {
			next_ = now + 170;
			return direction;
		}
		return 0;
	}

private:
	int x_ = 0, y_ = 0, direction_ = 0;
	uint64_t next_ = 0;
};

inline std::string WithoutMnemonics(std::string_view text) {
	std::string result;
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '&' && i + 1 < text.size()) {
			if (text[i + 1] == '&') {
				++i;
			} else if (text[i + 1] != ' ' && text[i + 1] != '\n') {
				continue;
			}
		}
		result += text[i];
	}
	return result;
}

inline float SliderValue(float value, float minimum, float maximum, float step) {
	value = std::clamp(value, minimum, maximum);
	if (value == minimum || value == maximum) {
		return value;
	}
	return std::clamp(minimum + std::round((value - minimum) / step) * step, minimum, maximum);
}

// Only settings with a working Switch consumer belong in the SDL frontend, the ones used most first.
// A key starting with '>' opens that page.
inline const std::vector<std::string_view> &LauncherSettingKeys(std::string_view section) {
	static const std::map<std::string_view, std::vector<std::string_view>> pages{
		{"General",
		 {"AutoLoadSaveState", "RewindSnapshotInterval", "ConfirmLoadState", "EnableCheats", "EnablePlugins", ">GeneralAdvanced"}},
		{"GeneralAdvanced", {"SaveStateSlotCount", "EnableStateUndo", "ScreenshotMode", "ScreenshotsAsPNG"}},
		{"CPU", {"CPUSpeed", ">Speed", "IOTimingMethod", "ForceLagSync2", ">CPUAdvanced"}},
		{"CPUAdvanced", {"CPUCore", "FastMemoryAccess", "CacheFullIsoInRam"}},
		{"Speed", {"AltSpeedPercent", "AltSpeedPercent2", "AnalogAltSpeedPercent"}},
		{"Graphics",
		 {"GraphicsBackend", "InternalResolution", ">DisplayLayout", ">Shaders", "FrameSkip", "AutoFrameSkip", "LimitFrameRateTo30",
		  "TextureFiltering", "AnisotropyLevel", "MultiSampleLevel", "ReplaceTextures", ">Textures", ">Performance", ">GraphicsAdvanced"}},
		{"GraphicsAdvanced",
		 {"VerticalSync", "LowLatencyPresent", "InflightFrames", "RenderDuplicateFrames", "Smart2DTexFiltering",
		  "ReplacementTextureLoadSpeed", "SoftwareRenderer"}},
		{"Textures", {"TexScalingLevel", "TexScalingType", "TexDeposterize"}},
		{"Performance", {"SkipBufferEffects", "SkipGPUReadbackMode", "BloomHack", "DepthRasterMode"}},
		{"Sound",
		 {"Enable", "GameVolume", "SwitchAudioBuffer", "UISound", "UIVolume", "UISoundTheme", "GamePreviewVolume", ">SoundAdvanced"}},
		{"SoundAdvanced", {"SwitchAudioBackend", "AudioSyncMode", "FillAudioGaps", "ReverbRelativeVolume", "AltSpeedRelativeVolume"}},
		{"SystemParam",
		 {">Firmware", "GameLanguage", "NickName", "ButtonPreference", "PSPModel", "HomeScreenStyle", "GameBootAnimation",
		  ">SystemParamAdvanced"}},
		{"SystemParamAdvanced", {"ParamDateFormat", "ParamTimeFormat", "DayLightSavings", "MemStickSize", ">DeveloperTools"}},
		{"Network",
		 {"EnableWlan", "proAdhocServer", "EnableAdhocServer", "InfrastructureUsername", ">NetworkChat", ">NetworkAdvanced"}},
		{"NetworkChat",
		 {"EnableNetworkChat", "ChatButtonPosition", "ChatScreenPosition", "ChatTimestamps", "EnableQuickChat", "QuickChat1", "QuickChat2",
		  "QuickChat3", "QuickChat4", "QuickChat5"}},
		{"NetworkAdvanced",
		 {"AdhocServerRelayMode", "AdhocUseUdp", "AdhocRelayModeEnetPdpReliable", "PortOffset", "InfrastructureAutoDNS", "PrimaryDNSServer",
		  "MinTimeout", "ForcedFirstConnect"}},
	};
	static const std::vector<std::string_view> empty;
	const auto page = pages.find(section);
	return page == pages.end() ? empty : page->second;
}

} // namespace SwitchLauncher
