// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "SDL/SwitchLauncherUtil.h"
#include "Common/SwitchUIColors.h"

#include <cassert>
#include <cstdio>
#include <set>

using namespace SwitchLauncher;

int main() {
	{
		// The game menu: a card, four tiles beside it and a row of buttons below.
		struct Rect {
			float x, y, w, h;
		};
		const std::vector<Rect> rects{{60, 100, 580, 452},	{658, 100, 272, 217}, {948, 100, 272, 217}, {658, 335, 272, 217},
									  {948, 335, 272, 217}, {60, 572, 120, 60},	  {192, 572, 240, 60},	{1100, 572, 120, 60}};
		assert(NearestRect(rects, 0, 1) == 1 && NearestRect(rects, 1, 1) == 2 && NearestRect(rects, 2, 1) == 2);
		assert(NearestRect(rects, 1, 2) == 3 && NearestRect(rects, 4, -2) == 2 && NearestRect(rects, 4, -1) == 3);
		assert(NearestRect(rects, 3, -1) == 0 && NearestRect(rects, 0, -2) == 0 && NearestRect(rects, 0, -1) == 0);
		assert(NearestRect(rects, 0, 2) == 5 && NearestRect(rects, 5, 1) == 6 && NearestRect(rects, 6, -2) == 0);
		assert(NearestRect(rects, 4, 2) == 7 && NearestRect(rects, 7, -2) == 4 && NearestRect(rects, 7, 2) == 7);
	}
	for (const auto dimensions : {std::pair{144, 80}, {480, 720}, {1280, 720}}) {
		int uploaded = 0, frames = 0;
		while (uploaded < dimensions.second) {
			const int rows = ArtworkUploadRows(dimensions.first, dimensions.second, uploaded, 512 * 1024);
			assert(rows > 0 && rows <= dimensions.second - uploaded);
			assert((size_t)rows * dimensions.first * 4 <= 512 * 1024);
			uploaded += rows;
			++frames;
		}
		assert(uploaded == dimensions.second);
		assert(frames <= 8);
	}
	assert(ArtworkUploadRows(0, 720, 0, 512 * 1024) == 0);
	assert(ArtworkUploadRows(480, 720, -1, 512 * 1024) == 0);
	assert(ArtworkUploadRows(480, 720, 720, 512 * 1024) == 0);
	assert(ArtworkUploadRows(1280, 720, 0, 1) == 1);
	assert(NormalizeLibraryPath("sdmc:/PSP/GAME/Test/EBOOT.PBP") == NormalizeLibraryPath("/psp/game/test/"));
	assert(NormalizeLibraryPath("/games/Test.ISO") == NormalizeLibraryPath("sdmc:/games/test.iso"));
	assert(NormalizeLibraryPath("usbfs0:/Games/Test.iso") != NormalizeLibraryPath("usbfs1:/Games/Test.iso"));
	assert(NormalizeLibraryPath("usbfs0:/Test/EBOOT.PBP") == NormalizeLibraryPath("usbfs0:/Test"));
	// Different dumps of one game must remain independently launchable.
	assert(NormalizeLibraryPath("/games/US/Test.iso") != NormalizeLibraryPath("/games/EU/Test.iso"));
	std::set<std::string> games;
	for (const char *path : {"sdmc:/PSP/GAME/Test", "/PSP/GAME/Test/EBOOT.PBP", "/games/A.iso", "sdmc:/games/a.iso"}) {
		games.insert(NormalizeLibraryPath(path));
	}
	assert(games.size() == 2);

	assert(LibraryPage(0, 1, 5, 2, 0, false) == 0);
	assert(LibraryPage(3, -1, 5, 2, 25, false) == 3);
	assert(LibraryPage(3, 1, 5, 2, 25, false) == 13);
	assert(LibraryPage(18, 1, 5, 2, 23, false) == 22);
	assert(LibraryPage(22, 1, 5, 2, 23, false) == 22);
	assert(LibraryPage(22, -1, 5, 2, 23, false) == 12);
	assert(LibraryPage(3, 1, 5, 2, 25, true) == 8);
	assert(LibraryPage(23, 1, 5, 2, 25, true) == 24);
	assert(LibraryPage(1, -1, 5, 2, 25, true) == 0);
	assert(LibraryMove(11, 2, 6, 2, 25) == 11);
	assert(LibraryMove(11, 1, 6, 2, 25) == 12);
	assert(LibraryMove(12, -1, 6, 2, 25) == 11);
	assert(LibraryMove(5, 2, 6, 2, 25) == 11);
	assert(LibraryMove(24, 2, 6, 2, 25) == 24);
	for (int columns = 3; columns <= 8; ++columns) {
		for (int rows = 1; rows <= 3; ++rows) {
			for (int count = 1; count <= 50; ++count) {
				for (int selected = 0; selected < count; ++selected) {
					for (int direction : {-2, 2}) {
						const int next = LibraryMove(selected, direction, columns, rows, count);
						assert(next >= 0 && next < count);
						assert(next / (columns * rows) == selected / (columns * rows));
					}
				}
			}
		}
	}
	{
		// The default grid: four wide icons side by side, three rows.
		const LibraryGrid grid = LayoutLibraryGrid(std::vector<bool>(26, true), 4, 3, 28);
		assert(grid.cells.size() == 26 && grid.rowCount == 7);
		assert(grid.cells[3].row == 0 && grid.cells[4].row == 1 && grid.cells[11].row == 2 && grid.cells[12].row == 3);
		assert(grid.cells[0].y == grid.cells[12].y && grid.cells[0].x == grid.cells[4].x);
	}
	assert(LayoutLibraryGrid({}, 4, 3, 28).cells.empty());
	for (int columns = 2; columns <= 6; ++columns) {
		for (int rows = 1; rows <= 4; ++rows) {
			for (float title : {0.f, 28.f}) {
				for (int pattern = 0; pattern < 4; ++pattern) {
					std::vector<bool> wide;
					for (int i = 0; i < 60; ++i) {
						wide.push_back(pattern == 0 || (pattern == 2 && i % 3) || (pattern == 3 && i % 7 == 0));
					}
					const LibraryGrid grid = LayoutLibraryGrid(wide, columns, rows, title);
					assert(grid.cells.size() == wide.size() && grid.cells.back().row == grid.rowCount - 1);
					for (size_t i = 0; i < grid.cells.size(); ++i) {
						const LibraryCell &cell = grid.cells[i];
						assert(cell.width > 0 && cell.height > 0);
						assert(cell.x >= 59.5f && cell.x + cell.width <= 1220.5f);
						assert(cell.y >= 104 && cell.y + cell.height + title <= 644);
						if (!i) {
							continue;
						}
						const LibraryCell &previous = grid.cells[i - 1];
						if (wide[i] != wide[i - 1]) {
							// Box art and wide icons are never on the same page.
							assert(cell.row % rows == 0 && cell.row > previous.row);
							continue;
						}
						assert(cell.width == previous.width && cell.height == previous.height);
						if (previous.row == cell.row) {
							assert(cell.x - previous.x - previous.width >= 24);
						} else {
							assert(cell.row == previous.row + 1);
							assert(cell.row % rows == 0 || cell.y >= previous.y + previous.height + title);
						}
					}
				}
			}
		}
	}
	bool trigger = false;
	assert(!TriggerPressed(12000, trigger));
	assert(TriggerPressed(32767, trigger));

	StickNavigation stick;
	stick.Axis(true, 32767);
	assert(stick.Next(0, false) == 0);
	assert(stick.Next(1000, false) == 0);
	assert(stick.Next(1001, true) == 1);
	stick.Reset();
	stick.Axis(false, 32767);
	const int delay = (int)NAV_REPEAT_DELAY_MS, repeat = delay + (int)NAV_REPEAT_INTERVAL_MS;
	assert(stick.Next(0, false) == 2);
	assert(stick.Next(delay - 1, false) == 0);
	assert(stick.Next(delay, false) == 2);
	for (int now = delay + 1; now < repeat; ++now) {
		stick.Axis(false, now & 1 ? 30000 : 26000);
		assert(stick.Next(now, false) == 0);
	}
	assert(stick.Next(repeat, false) == 2);
	stick.Axis(false, 15000);
	assert(stick.Next(repeat + 1, false) == 0);
	stick.Axis(false, 0);
	assert(stick.Next(repeat + 2, false) == 0);
	stick.Axis(false, -32768);
	assert(stick.Next(repeat + 3, false) == -2);
	assert(SwitchUI::StatusColor(true) == 0xff78dc78);
	assert(SwitchUI::StatusColor(false) == 0xff737deb);
	assert(!TriggerPressed(31000, trigger));
	assert(!TriggerPressed(0, trigger));
	assert(TriggerPressed(32767, trigger));

	assert(WithoutMnemonics("R&eset") == "Reset");
	assert(WithoutMnemonics("&Back") == "Back");
	assert(WithoutMnemonics("Save && load") == "Save & load");
	assert(WithoutMnemonics("Library & storage") == "Library & storage");
	assert(WithoutMnemonics("Ré&initialiser") == "Réinitialiser");
	assert(WithoutMnemonics("リセット (&E)") == "リセット");
	assert(WithoutMnemonics("保存(&S)...") == "保存...");

	assert(SliderValue(334.1f, 0, 1000, 1) == 334);
	assert(SliderValue(-10, 0, 1000, 1) == 0);
	assert(SliderValue(1100, 0, 1000, 1) == 1000);
	assert(SliderValue(65535, 0, 65535, 100) == 65535);
	assert(std::abs(SliderValue(.369f, .02f, .98f, .01f) - .37f) < .0001f);

	// Every setting is on one page, and every page can be reached from the settings menu.
	std::vector<std::string_view> sections{"CPU", "Graphics", "Sound", "SystemParam", "Network"};
	const std::set<std::string_view> otherPages{"DisplayLayout", "Shaders", "Firmware", "RemoteDiscs"};
	std::set<std::string_view> seen;
	for (size_t i = 0; i < sections.size(); ++i) {
		const auto &keys = LauncherSettingKeys(sections[i]);
		assert(!keys.empty());
		for (auto key : keys) {
			assert(seen.insert(key).second);
			if (key[0] == '>') {
				if (!otherPages.count(key.substr(1))) {
					sections.push_back(key.substr(1));
				}
				continue;
			}
			assert(key != "FileLogging" && key != "CheckForNewVersion" && key != "DiscordRichPresence");
			assert(key != "VulkanDevice" && key != "CameraDevice" && key != "ExternalDisplay" && key != "GpuLogProfiler");
			assert(key != "AndroidAudioBackend" && key != "AudioDevice" && key != "MicDevice" && key != "HapticFeedback");
			// Free space is always read quickly here, so it's always accurate.
			assert(key != "EnableUPnP" && key != "ReportAccurateFreeStorageSpace");
		}
	}
	assert(LauncherSettingKeys("Graphics")[1] == "InternalResolution" && LauncherSettingKeys("Graphics")[2] == "VerticalSync");
	assert(LauncherSettingKeys("Sound")[0] == "SwitchAudioBackend");
	for (auto key : {"ForceLagSync2", "CacheFullIsoInRam", "LimitFrameRateTo30", "UISound", "UIVolume", "UISoundTheme", "GamePreviewVolume",
					 "HomeScreenStyle", "GameBootAnimation", "LLEUtilityDialogs"}) {
		assert(seen.count(key));
	}
	assert(LauncherSettingKeys("Debugger").empty());
	puts("Switch launcher: library identity, paging, labels, slider bounds and supported settings passed");
	return 0;
}
