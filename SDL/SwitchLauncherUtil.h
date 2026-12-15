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

// The closest box in a direction (-1 left, 1 right, -2 up, 2 down), or from if there's none.
template <typename Rect>
int NearestRect(const std::vector<Rect> &rects, int from, int direction) {
	const Rect &origin = rects[from];
	const bool vertical = std::abs(direction) == 2;
	int best = from;
	float bestScore = 1e9f;
	for (int i = 0; i < (int)rects.size(); ++i) {
		const Rect &rect = rects[i];
		const float distance = vertical ? (direction > 0 ? rect.y - (origin.y + origin.h) : origin.y - (rect.y + rect.h))
										: (direction > 0 ? rect.x - (origin.x + origin.w) : origin.x - (rect.x + rect.w));
		if (i == from || distance < -1) {
			continue;
		}
		// Boxes next to this one come before those off to a side.
		const float aside = vertical ? std::max({0.f, rect.x - (origin.x + origin.w), origin.x - (rect.x + rect.w)})
									 : std::max({0.f, rect.y - (origin.y + origin.h), origin.y - (rect.y + rect.h)});
		const float offset = vertical ? std::abs(rect.x - origin.x) : std::abs(rect.y - origin.y);
		const float score = distance + aside * 4 + offset * .1f;
		if (score < bestScore) {
			bestScore = score;
			best = i;
		}
	}
	return best;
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

// `columns` wide icons fit side by side. Box art is narrower, so more of it does. The two never share a page:
// where the shape changes, a new page starts.
inline LibraryGrid LayoutLibraryGrid(const std::vector<bool> &wide, int columns, int rows, float titleHeight) {
	constexpr float left = 60, top = 104, areaWidth = 1160, areaHeight = 540, columnGap = 24, rowGap = 12;
	const int count = (int)wide.size();
	LibraryGrid grid;
	if (!count || columns <= 0 || rows <= 0) {
		return grid;
	}
	for (int begin = 0; begin < count;) {
		const bool icons = wide[begin];
		const int end = (int)(std::find(wide.begin() + begin, wide.end(), !icons) - wide.begin());
		float height = (areaHeight - (rows - 1) * rowGap) / rows - titleHeight;
		if (icons) {
			height = std::min(height, (areaWidth - (columns - 1) * columnGap) / columns * ICON_ASPECT);
		}
		height = std::floor(height);
		const float width = std::floor(icons ? height / ICON_ASPECT : height * 2 / 3);
		const int perRow = icons ? columns : std::max(1, (int)((areaWidth + columnGap) / (width + columnGap)));
		// What is left over a full row goes between its cards, unless that would pull them apart.
		const float room = perRow > 1 ? (areaWidth - perRow * (width + columnGap) + columnGap) / (perRow - 1) : 0;
		const float gap = columnGap + (room <= 24 ? room : 0);
		const float x = left + (areaWidth - perRow * (width + gap) + gap) / 2;
		const float pitch = height + titleHeight + rowGap;
		const int firstRow = (grid.rowCount + rows - 1) / rows * rows, rowCount = (end - begin + perRow - 1) / perRow;
		const float y = top + (areaHeight + rowGap - rows * pitch) / 2;
		for (int i = 0; i < end - begin; ++i) {
			const int row = i / perRow;
			grid.cells.push_back({firstRow + row, x + i % perRow * (width + gap), y + row % rows * pitch, width, height});
		}
		grid.rowCount = firstRow + rowCount;
		begin = end;
	}
	return grid;
}

inline bool TriggerPressed(int value, bool &previous) {
	const bool pressed = value > 18000;
	const bool rising = pressed && !previous;
	previous = pressed;
	return rising;
}

// A held direction moves once, again after the delay, then at every interval (ms).
constexpr uint64_t NAV_REPEAT_DELAY_MS = 300, NAV_REPEAT_INTERVAL_MS = 120;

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
			next_ = now + NAV_REPEAT_DELAY_MS;
			return direction;
		}
		if (direction && now >= next_) {
			next_ = now + NAV_REPEAT_INTERVAL_MS;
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
		// Languages without Latin letters add the key in parentheses.
		if (text.substr(i, 2) == "(&" && i + 3 < text.size() && text[i + 3] == ')') {
			while (!result.empty() && result.back() == ' ') {
				result.pop_back();
			}
			i += 3;
			continue;
		}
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
// A key starting with '>' opens that page, and "-" starts a new group.
inline const std::vector<std::string_view> &LauncherSettingKeys(std::string_view section) {
	static const std::map<std::string_view, std::vector<std::string_view>> pages{
		{"CPU",
		 {"CPUSpeed", ">Speed", "EnableCheats", "AutoLoadSaveState", "ConfirmLoadState", "SaveStateSlotCount", "EnableStateUndo",
		  "RewindSnapshotInterval", "EnablePlugins", "CacheFullIsoInRam", "IOTimingMethod", "ForceLagSync2", "CPUCore"}},
		{"Speed", {"AltSpeedPercent", "AltSpeedPercent2", "AnalogAltSpeedPercent"}},
		{"Graphics",
		 {"GraphicsBackend", "InternalResolution", "VerticalSync", ">DisplayLayout", "-", "FrameSkip", "AutoFrameSkip", "LimitFrameRateTo30",
		  "TextureFiltering", "AnisotropyLevel", "MultiSampleLevel", ">Textures", ">GraphicsAdvanced"}},
		{"GraphicsAdvanced",
		 {">Performance", ">Shaders", "ReplaceTextures", "ReplacementTextureLoadSpeed", "Smart2DTexFiltering", "RenderDuplicateFrames",
		  "LowLatencyPresent", "InflightFrames"}},
		{"Textures", {"TexScalingLevel", "TexScalingType", "TexDeposterize"}},
		{"Performance", {"SkipBufferEffects", "SkipGPUReadbackMode", "BloomHack", "DepthRasterMode"}},
		{"Sound",
		 {"SwitchAudioBackend", "Enable", "GameVolume", "SwitchAudioBuffer", "AudioSyncMode", "FillAudioGaps", "ReverbRelativeVolume",
		  "AltSpeedRelativeVolume", "UISound", "UIVolume", "UISoundTheme", "GamePreviewVolume"}},
		{"SystemParam",
		 {">Firmware", "GameLanguage", "NickName", "ButtonPreference", "PSPModel", "HomeScreenStyle", "GameBootAnimation",
		  ">SystemParamAdvanced"}},
		{"SystemParamAdvanced",
		 {"ParamDateFormat", "ParamTimeFormat", "MemStickSize", "LLEUtilityDialogs",
#if !defined(__SWITCH2__)
		  "EmulateMediaEngine",
#endif
		 }},
		{"Network",
		 {"EnableWlan", "proAdhocServer", "EnableAdhocServer", "InfrastructureUsername", ">RemoteDiscs", ">NetworkAdvanced"}},
		{"NetworkAdvanced",
		 {"AdhocServerRelayMode", "AdhocUseUdp", "AdhocRelayModeEnetPdpReliable", "InfrastructureAutoDNS", "PrimaryDNSServer"}},
	};
	static const std::vector<std::string_view> empty;
	const auto page = pages.find(section);
	return page == pages.end() ? empty : page->second;
}

} // namespace SwitchLauncher
