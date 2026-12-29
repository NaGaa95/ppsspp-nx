// Copyright (c) 2012- PPSSPP Project.
// Launcher layout adapted from Cemu-NX and Dolphin-NX (GPL-2.0-or-later).
// SPDX-License-Identifier: GPL-2.0-or-later

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "SDL/SwitchLauncher.h"
#include "SDL/SwitchLauncherUtil.h"
#include "SDL/SwitchInputNames.h"
#include "Common/SwitchUIColors.h"
#include "Common/Common.h"
#include "Common/Log.h"

#include <SDL3/SDL.h>
#include <switch.h>
#if defined(__SWITCH2__)
#include "Common/nx2_platform.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>

#include "SDL/SwitchText.h"
#include "Common/Render/AtlasGen.h"
#include "UI/UIAtlas.h"
#include "ext/jpge/jpgd.h"
#include "Common/Data/Format/IniFile.h"
#include "Common/Data/Format/PNGLoad.h"
#include "Common/File/DirListing.h"
#include "Common/File/FileUtil.h"
#include "Common/File/SwitchStorage.h"
#include "Common/GPU/Vulkan/SwitchLSFG.h"
#include "Common/StringUtils.h"
#include "Common/Data/Text/Parsers.h"
#include "Common/System/Request.h"
#include "Common/Thread/ThreadUtil.h"
#include "Core/Config.h"
#include "Core/RetroAchievements.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/KeyMap.h"
#include "Core/CwCheat.h"
#include "Core/FileLoaders/PS1EbootFileLoader.h"
#include "Core/HLE/sceCtrl.h"
#include "Core/HLE/sceUtility.h"
#include "Common/File/VFS/SevenZipFileReader.h"
#include "Common/File/VFS/VFS.h"
#include "SDL/SDLJoystick.h"
#include <sys/stat.h>
#include <unistd.h>
#include <curl/curl.h>
#include "Common/Data/Format/JSONReader.h"
#include "Common/File/PathBrowser.h"
#include "Core/WebServer.h"
#include "Core/HLE/sceUmd.h"
#include "ext/rcheevos/include/rc_client.h"
#include "Core/Loaders.h"
#include "Core/MemMap.h"
#include "GPU/Common/Overlay.h"
#include "GPU/Common/PostShader.h"
#include "UI/AdhocServerScreen.h"
#include "UI/FirmwareSounds.h"
#include "UI/GameBootAnimation.h"
#include "UI/ImposeHome.h"
#include "UI/TiltAnalogSettingsScreen.h"
#include "Common/Data/Text/WrapText.h"
#include "Core/Util/PathUtil.h"
#include "SDL/NKCodeFromSDL.h"
#include "Common/SwitchSaltyNX.h"
#include "Core/ConfigSettings.h"
#include "Core/System.h"
#include "Core/SaveState.h"
#include "Core/Util/RecentFiles.h"
#include "UI/BackgroundAudio.h"
#include "UI/CwCheatScreen.h"
#include "UI/GameInfoCache.h"
#if !defined(__SWITCH2__)
#include "UI/SwitchForwarderInstaller.h"
#endif
#include "UI/SwitchLibrary.h"
#include "UI/SwitchPicture.h"
#include "UI/SwitchSteamGridDB.h"
#include "UI/SwitchUpdate.h"
#include "UI/GamePacker.h"
#include "Core/Util/PSARUnpack.h"
#include "Core/Util/GameManager.h"

namespace SwitchLauncher {
namespace {

constexpr const char *CONFIG_PATH = "/switch/ppsspp-nx/launcher.ini";
constexpr const char *ART_DIRECTORY = "/switch/ppsspp-nx/covers";
constexpr int WIDTH = 1280;
constexpr int HEIGHT = 720;
constexpr size_t MAX_ARTWORK = 160;
constexpr size_t MAX_ARTWORK_BYTES = 64 * 1024 * 1024;
constexpr size_t MAX_DECODED = 4;
constexpr size_t ARTWORK_UPLOAD_BYTES = 512 * 1024;
constexpr size_t MAX_TEXT_BYTES = 12 * 1024 * 1024;  // for text up to 1080p: see TextBudget

// Text textures are at output resolution: scale the 1080p budget by area.
size_t TextBudget(float fontScale) {
	const float scale = std::max(1.5f, fontScale) / 1.5f;
	return (size_t)((float)MAX_TEXT_BYTES * scale * scale);
}

bool LoadLauncherConfig(IniFile &config) {
	return config.Load(Path(CONFIG_PATH)) || config.Load(Path(std::string(CONFIG_PATH) + SwitchStorage::kReplacedSuffix));
}

bool WriteLauncherConfig(IniFile &config) {
	const Path temporary(std::string(CONFIG_PATH) + ".tmp");
	return config.Save(temporary) && SwitchStorage::RenameOver(temporary, Path(CONFIG_PATH));
}

// A complete new version of a file in place of the old one.
bool ReplaceFile(const Path &path, std::string_view data) {
	const Path temporary(path.ToString() + ".tmp");
	if (File::WriteDataToFile(false, data.data(), data.size(), temporary) && SwitchStorage::RenameOver(temporary, path)) {
		return true;
	}
	File::Delete(temporary, true);
	return false;
}

std::string Lower(std::string value) {
	std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return (char)std::tolower(c); });
	return value;
}

uint64_t Hash(std::string_view value) {
	uint64_t result = 14695981039346656037ULL;
	for (unsigned char c : value) {
		result = (result ^ c) * 1099511628211ULL;
	}
	return result;
}

std::string_view PlainTranslation(std::string_view text) {
	if (text.find('&') == std::string_view::npos) {
		return text;
	}
	static std::map<std::string, std::string> cache;
	static std::mutex mutex;
	std::lock_guard<std::mutex> guard(mutex);
	return cache.try_emplace(std::string(text), WithoutMnemonics(text)).first->second;
}

std::string_view Tr(std::string_view english) {
	const std::string key = "NX." + ReplaceAll(std::string(english), "\n", "\\n");
	const auto category = GetI18NCategory(I18NCat::MAINMENU);
	const auto &values = category->GetMap();
	const auto found = values.find(key);
	if (found != values.end()) {
		return PlainTranslation(found->second.text);
	}
	// Dialog has the words every screen uses. DesktopUI is a menu bar, where words like "Reset" mean something else.
	static const std::vector<I18NCat> categories = [] {
		std::vector<I18NCat> order{I18NCat::DIALOG};
		for (size_t i = 0; i < (size_t)I18NCat::CATEGORY_COUNT; ++i) {
			if ((I18NCat)i != I18NCat::DIALOG && (I18NCat)i != I18NCat::DESKTOPUI) {
				order.push_back((I18NCat)i);
			}
		}
		order.push_back(I18NCat::DESKTOPUI);
		return order;
	}();
	for (const I18NCat cat : categories) {
		const auto category = GetI18NCategory(cat);
		if (!category) {
			continue;
		}
		const auto &map = category->GetMap();
		const auto entry = map.find(english);
		if (entry != map.end()) {
			return PlainTranslation(entry->second.text);
		}
	}
	return PlainTranslation(english);
}

// Literals are UI text; strings and views can contain user titles and file paths.
class UiText {
public:
	UiText() = default;
	UiText(const char *value) : value_(Tr(value)) {}
	UiText(const std::string &value) : value_(value) {}
	UiText(std::string_view value) : value_(value) {}
	operator std::string_view() const { return value_; }

private:
	std::string_view value_;
};

uint8_t *DecodeArtwork(const std::string &data, int *width, int *height) {
	uint8_t *pixels = nullptr;
	if (data.empty()) {
		return nullptr;
	}
	pngLoadPtr((const uint8_t *)data.data(), data.size(), width, height, &pixels, 4096, 4096);
	if (!pixels && data.size() < INT_MAX) {
		jpgd::jpeg_decoder_mem_stream stream((const uint8_t *)data.data(), (unsigned)data.size());
		jpgd::jpeg_decoder header(&stream);
		int components = 0;
		if (header.get_error_code() == jpgd::JPGD_SUCCESS && header.get_width() <= 4096 && header.get_height() <= 4096) {
			pixels = jpgd::decompress_jpeg_image_from_memory((const uint8_t *)data.data(), (int)data.size(), width, height, &components, 4);
		}
	}
	if (*width <= 0 || *height <= 0 || *width > 4096 || *height > 4096) {
		free(pixels);
		return nullptr;
	}
	return pixels;
}

std::string ArtKey(const Path &path) {
	// Direct EBOOT selection and its game folder share artwork and launch history.
	const bool eboot = path.Type() == PathType::NATIVE && path.CanNavigateUp() && Lower(path.GetFilename()) == "eboot.pbp";
	const Path identity = eboot ? path.NavigateUp() : path;
	return StringFromFormat("%016llx", (unsigned long long)Hash(SwitchLibrary::MakeForwarderTarget(identity)));
}

std::string StableGameIdentity(const Path &path) {
	if (path.Type() != PathType::NATIVE) {
		return path.ToString();
	}
	// Normalize the native relative path before USB/SMB forwarders hex-encode it.
	return SwitchLibrary::MakeForwarderTarget(Path(NormalizeLibraryPath(path.ToString())));
}

// What is in a folder but its hidden files, by name.
std::vector<File::FileInfo> FolderEntries(const Path &folder) {
	std::vector<File::FileInfo> entries;
	SwitchStorage::ListFolder(folder, &entries);
	entries.erase(std::remove_if(entries.begin(), entries.end(), [](const auto &entry) { return entry.name[0] == '.'; }), entries.end());
	std::sort(entries.begin(), entries.end());
	return entries;
}

// For something that waits for it: before what the library still has to read of all the other games.
std::shared_ptr<GameInfo> InfoNow(const Path &path, GameInfoFlags flags) {
	return g_gameInfoCache->GetInfo(nullptr, path, flags, nullptr, GameInfoFlags::EMPTY, TaskPriority::HIGH);
}

bool SameOrBelow(const Path &source, const Path &target) {
	// SD paths have two spellings, and FAT/exFAT paths are case insensitive.
	auto normalized = [](const Path &path) {
		std::string result = Lower(path.ToString());
		if (result.rfind("sdmc:/", 0) == 0) {
			result.erase(0, 5);
		}
		while (result.size() > 1 && result.back() == '/') {
			result.pop_back();
		}
		return result;
	};
	const std::string a = normalized(source), b = normalized(target);
	if (a.empty() || b.empty()) {
		return true;
	}
	return a == b || (b.size() > a.size() && b.compare(0, a.size(), a) == 0 && (a.back() == '/' || b[a.size()] == '/'));
}

struct Entry {
	Path path;
	std::string identity;
	std::string key;
	std::string title;
	std::string id;
	bool customConfig = false;
	// A downloaded or imported cover is box art (portrait). Without one, the game's own wide icon is shown.
	bool coverArt = false;
	bool vsh = false;
	bool ps1 = false;
	bool known = false;
	GameRegion region = GameRegion::UNKNOWN;
	std::shared_ptr<GameInfo> info;
};

// The layout of every page: a header, a panel below it, and button hints at the bottom.
constexpr float MARGIN = 60, HEADER_TOP = 34, TOP = 100, PANEL_HEIGHT = 534, FOOTER_TOP = 656;
// The settings' categories are on the left of the panel.
constexpr float RAIL_PANEL = 342, RAIL_PITCH = 54;
constexpr SDL_FRect SETTINGS_BUTTON{WIDTH - MARGIN - 52, HEADER_TOP, 52, 52};
constexpr SDL_FRect EMPTY_BUTTON{WIDTH / 2 - 150, HEIGHT / 2 + 26, 300, 56};
// How much of the background the pages and the library cover, out of 255.
constexpr uint8_t PAGE_DIM = 158, LIBRARY_DIM = 87;
constexpr int RECENT_PAGE = 5;
constexpr std::array<int, 2> ROUND_SIZES{32, 96};

constexpr SDL_Color SdlColor(uint32_t color) { return {(uint8_t)color, (uint8_t)(color >> 8), (uint8_t)(color >> 16), (uint8_t)(color >> 24)}; }
constexpr SDL_Color INK = SdlColor(SwitchUI::INK), SOFT = SdlColor(SwitchUI::SOFT), DISABLED = SdlColor(SwitchUI::DISABLED);
constexpr SDL_Color ON_INK = SdlColor(SwitchUI::ON_INK), TILE = SdlColor(SwitchUI::TILE), TILE_FOCUSED = SdlColor(SwitchUI::TILE_FOCUSED);
constexpr SDL_Color TILE_SELECTED = SdlColor(SwitchUI::TILE_SELECTED), POPUP = SdlColor(SwitchUI::POPUP);
constexpr SDL_Color ACCENT = SdlColor(SwitchUI::ACCENT), BLUE = SdlColor(SwitchUI::BLUE), GREEN = SdlColor(SwitchUI::GREEN), ORANGE = SdlColor(SwitchUI::ORANGE);
constexpr SDL_Color VIOLET = SdlColor(SwitchUI::VIOLET), RED = SdlColor(SwitchUI::RED);
constexpr SDL_Color TILE_SWITCH = SdlColor(SwitchUI::TILE_SWITCH), ROW_SWITCH = SdlColor(SwitchUI::ROW_SWITCH);
constexpr SDL_Color SWITCH_OFF = SdlColor(SwitchUI::SWITCH_OFF);

// Sets a variable until the end of the scope.
template <typename T>
class Restore {
public:
	template <typename U>
	Restore(T &target, U value) : target_(target), previous_(std::exchange(target, T(std::move(value)))) {}
	~Restore() { target_ = std::move(previous_); }
	Restore(const Restore &) = delete;
	Restore &operator=(const Restore &) = delete;

private:
	T &target_;
	T previous_;
};

// Limits drawing to a box, within the one it's already limited to, until the end of the scope.
class Clip {
public:
	Clip(SDL_Renderer *renderer, SDL_FRect box) : renderer_(renderer), clipped_(SDL_RenderClipEnabled(renderer)) {
		SDL_GetRenderClipRect(renderer, &previous_);
		const int x = (int)std::floor(box.x), y = (int)std::floor(box.y);
		SDL_Rect rect{x, y, (int)std::ceil(box.x + box.w) - x, (int)std::ceil(box.y + box.h) - y};
		if (clipped_ && !SDL_GetRectIntersection(&rect, &previous_, &rect)) {
			rect = {0, 0, 0, 0};
		}
		SDL_SetRenderClipRect(renderer, &rect);
	}
	~Clip() { SDL_SetRenderClipRect(renderer_, clipped_ ? &previous_ : nullptr); }
	Clip(const Clip &) = delete;
	Clip &operator=(const Clip &) = delete;

private:
	SDL_Renderer *renderer_;
	SDL_Rect previous_{};
	bool clipped_;
};

enum class Theme {
	WAVES,
	SYMBOLS,
	CLASSIC,
};
// In launcher.ini.
constexpr const char *THEME_KEYS[] = {"waves", "symbols", "classic"};
// The tab the library opens on, in LibraryView order.
constexpr const char *START_PAGE_KEYS[] = {"recent", "all", "favorites"};
constexpr const char *START_PAGE_NAMES[] = {"Recent", "All games", "Favorites"};
constexpr const char *THEME_NAMES[] = {"PPSSPP 2.0", "PPSSPP 1.x", "Classic"};

// The start page is one of the first three.
enum LibraryView {
	VIEW_RECENT,
	VIEW_ALL,
	VIEW_FAVORITES,
	VIEW_STORE,
};
// The top bar, from left to right. The settings come after the last one.
constexpr int TABS[] = {VIEW_RECENT, VIEW_ALL, VIEW_STORE, VIEW_FAVORITES};
constexpr int TAB_COUNT = (int)std::size(TABS);

int TabOf(int view) { return (int)(std::find(std::begin(TABS), std::end(TABS), view) - std::begin(TABS)); }

constexpr int STORE_COLUMNS = 5, STORE_ROWS = 2;

// An entry of the homebrew store.
struct Product {
	std::string name, description, author, file, download, icon, license, website;
	uint64_t size = 0;
	bool installed = false;
};

struct Texture {
	SDL_Texture *texture = nullptr;
	uint64_t use = 0;
	size_t bytes = 0;
};

struct Decode {
	uint64_t revision = 0;
	std::string url;
	std::string key;
	std::string data;
	Path path;
	Path gamePath;
	std::shared_ptr<GameInfo> info;
	// The largest it is shown in
	int width = 480, height = 720;
};

struct Pixels {
	uint64_t revision = 0;
	std::string key;
	int width = 0;
	int height = 0;
	std::vector<uint8_t> data;
};

// Handheld, or of the TV
SDL_Point ScreenSize() {
#if defined(__SWITCH2__)
	nx2DisplayUpdate();
	u32 width = 0, height = 0;
	nx2DisplaySize(&width, &height);
	return {(int)width, (int)height};
#else
	return appletGetOperationMode() == AppletOperationMode_Handheld ? SDL_Point{1280, 720} : SDL_Point{1920, 1080};
#endif
}

// What launcher.ini remembers of a game, for the time until its file is read again.
std::string KnownGame(const Entry &game) {
	return StringFromFormat("%d|%d|%s|%s", (int)game.region, game.ps1 ? 1 : 0, game.id.empty() ? "-" : game.id.c_str(), game.title.c_str());
}

void ReadKnownGame(const std::string &text, Entry *game) {
	int region = 0, ps1 = 0, length = 0;
	char id[32]{};
	if (sscanf(text.c_str(), "%d|%d|%31[^|]|%n", &region, &ps1, id, &length) != 3 || !length || !text[length]) {
		return;
	}
	game->region = (GameRegion)region;
	game->ps1 = ps1 != 0;
	game->id = strcmp(id, "-") ? id : "";
	game->title = text.substr(length);
	game->known = true;
}

std::string BindingName(const KeyMap::MultiInputMapping &binding) {
	std::string text;
	for (const auto &mapping : binding.mappings) {
		if (!text.empty()) {
			text += " + ";
		}
		if (const char *name = GamepadInputName(mapping)) {
			text += Tr(name);
		} else {
			if (mapping.deviceId == DEVICE_ID_KEYBOARD) {
				text += std::string(Tr("Keyboard")) + " ";
			}
			text += KeyMap::GetKeyOrAxisName(mapping);
		}
	}
	return text;
}

struct Card {
	std::string title, subtitle, metadata, description, image;
	Entry icon;
	std::function<void()> open;
};

// An On/Off value, drawn as a switch.
struct Toggle {
	bool on = false;
};

// A value that left and right change, drawn between two arrows.
struct Stepped {
	explicit Stepped(UiText text) : value((std::string_view)text) {}
	std::string value;
};

struct Row {
	Row() = default;
	Row(UiText labelText, UiText valueText, std::function<void(int)> action = {}, std::function<void()> restore = {}, bool active = true,
		std::string help = {})
		: label((std::string_view)labelText), value((std::string_view)valueText), change(std::move(action)), reset(std::move(restore)),
		  enabled(active), description(std::move(help)) {}
	Row(UiText labelText, Toggle state, std::function<void(int)> action, std::function<void()> restore = {}, bool active = true,
		std::string help = {})
		: Row(labelText, state.on ? "On" : "Off", std::move(action), std::move(restore), active, std::move(help)) {
		toggle = state;
	}
	Row(UiText labelText, Stepped state, std::function<void(int)> action, std::function<void()> restore = {}, bool active = true,
		std::string help = {})
		: Row(labelText, state.value, std::move(action), std::move(restore), active, std::move(help)) {
		stepped = true;
	}
	bool OpensPage() const { return opens || value == ">" || value == "+"; }
	bool HasInfo() const { return !button && (!description.empty() || !OpensPage()); }
	std::string label;
	std::string value;
	std::function<void(int)> change;
	std::function<void()> reset;
	bool enabled = true;
	std::string description;
	SDL_Color valueColor{};
	std::optional<Toggle> toggle;
	bool stepped = false;
	// The first of a new group of rows.
	bool group = false;
	const char *icon = nullptr;
	// Has the arrow of a row that opens a page, beside its value.
	bool opens = false;
	// Drawn as a wide button below the other rows, with its value under it. Only the last row can be one.
	bool button = false;
};

// The reset action of a row. A setting that already has its default value has none.
template <typename T, typename D>
std::function<void()> ResetTo(T *value, D defaultValue) {
	if (*value == (T)defaultValue) {
		return {};
	}
	return [value, defaultValue] { *value = (T)defaultValue; };
}
std::function<void()> ResetTo(int *value) { return ResetTo(value, Config::GetDefaultValueInt(value)); }
std::function<void()> ResetTo(float *value) { return ResetTo(value, Config::GetDefaultValueFloat(value)); }
std::function<void()> ResetTo(bool *value) { return ResetTo(value, Config::GetDefaultValueBool(value)); }

struct RowPage {
	Entry *preview = nullptr;
	int sectionStart = -1;
	std::string_view firstSection;
	std::string_view secondSection;
	std::string_view eyebrow;
	std::string context;
	std::string imageUrl;
	std::function<bool(int, const SDL_Event &)> input;
	std::string hints;
	bool horizontalChanges = true;
	std::function<bool()> close;
};

// The settings while they're open: their categories, next to the page of the selected one.
struct Rail {
	struct Category {
		const char *icon;
		const char *label;
		std::function<void()> open;
	};
	enum Focus { PAGE, CATEGORIES, SCOPE };

	std::vector<Category> categories;
	// Set in a game's settings, which can be its own or those of all games.
	Entry *entry = nullptr;
	bool ownSettings = true;
	bool clearSettings = false;
	// When closing the game's settings.
	bool updateAchievements = false;
	int selected = 0;
	Focus focus = CATEGORIES;
	// How many pages are open in the category.
	int depth = 0;
	// The category to show next, which closes the open pages. Without one, leaving the category closes the settings.
	int jump = -1;
	// Closes the settings, with all open pages.
	bool left = false;
	SDL_FRect scopeRect{};
	float scopeMiddle = 0;
};

#if defined(__SWITCH2__)
// Joy-Con mouse (HID Nmouse, both Joy-Cons and a USB mouse merged): a cursor whose click is sent as an SDL finger.
class JoyConMouse {
public:
	~JoyConMouse() {
		Stop();
		if (filterSet_) {
			SDL_SetEventFilter(nullptr, nullptr);
		}
	}

	void Start(SDL_WindowID window) {
		if (thread_.joinable()) {
			return;
		}
		window_ = window;
		stop_.store(false, std::memory_order_release);
		if (!filterSet_) {
			// Once: SDL_SetEventFilter drops the queued events, and the filter passes everything while the mouse is off.
			SDL_SetEventFilter(&JoyConMouse::Filter, this);
			filterSet_ = true;
		}
		thread_ = std::thread([this] { Run(); });
	}

	// Before a game starts: it gets the touch screen and the shoulder buttons back.
	void Stop() {
		if (!thread_.joinable()) {
			return;
		}
		stop_.store(true, std::memory_order_release);
		thread_.join();
		down_.store(false, std::memory_order_relaxed);
		movedAt_.store(0, std::memory_order_relaxed);
		x_.store(-1, std::memory_order_relaxed);
	}

	bool InUse() const {
		const uint64_t moved = movedAt_.load(std::memory_order_relaxed);
		return down_.load(std::memory_order_relaxed) || (moved && SDL_GetTicks() - moved < SHOWN_MS);
	}

	// An arrow at the cursor, drawn last.
	void Draw(SDL_Renderer *renderer) const {
		const int x = x_.load(std::memory_order_relaxed), y = y_.load(std::memory_order_relaxed);
		if (x < 0 || !InUse()) {
			return;
		}
		const float fx = (float)x, fy = (float)y;
		const SDL_FColor edge{20 / 255.f, 24 / 255.f, 32 / 255.f, .92f}, fill{.98f, .99f, 1.f, 1.f};
		const SDL_Vertex outline[] = {{{fx - 1.5f, fy - 2.5f}, edge, {0, 0}}, {{fx - 1.5f, fy + 21.f}, edge, {0, 0}},
									  {{fx + 16.f, fy + 15.5f}, edge, {0, 0}}};
		const SDL_Vertex arrow[] = {{{fx, fy}, fill, {0, 0}}, {{fx, fy + 17.f}, fill, {0, 0}}, {{fx + 12.5f, fy + 13.f}, fill, {0, 0}}};
		SDL_Rect clip{};
		const bool clipped = SDL_RenderClipEnabled(renderer) && SDL_GetRenderClipRect(renderer, &clip);
		SDL_SetRenderClipRect(renderer, nullptr);
		SDL_RenderGeometry(renderer, nullptr, outline, 3, nullptr, 0);
		SDL_RenderGeometry(renderer, nullptr, arrow, 3, nullptr, 0);
		if (clipped) {
			SDL_SetRenderClipRect(renderer, &clip);
		}
	}

private:
	static constexpr SDL_FingerID FINGER = 0x4A434D53;
	static constexpr uint64_t SHOWN_MS = 4000;

	void Push(SDL_EventType type, int x, int y, float dx = 0.f, float dy = 0.f) const {
		SDL_Event event{};
		event.type = type;
		event.tfinger.timestamp = SDL_GetTicksNS();
		event.tfinger.touchID = FINGER;
		event.tfinger.fingerID = FINGER;
		event.tfinger.x = std::clamp((float)x / WIDTH, 0.f, 1.f);
		event.tfinger.y = std::clamp((float)y / HEIGHT, 0.f, 1.f);
		event.tfinger.dx = dx;
		event.tfinger.dy = dy;
		event.tfinger.pressure = type == SDL_EVENT_FINGER_UP ? 0.f : 1.f;
		event.tfinger.windowID = window_;
		SDL_PushEvent(&event);
	}

	void Run() {
		if (R_FAILED(hidInitializeNmouse(nullptr, 0, WIDTH, HEIGHT, HidNmousePointerType_Default))) {
			return;
		}
		hidSetMergedNmouseSourceTypes(HidNmouseType_JoyLeft | HidNmouseType_JoyRight | HidNmouseType_StandardMouse);
		uint64_t lastSample = 0;
		int lastX = -1, lastY = -1;
		while (!stop_.load(std::memory_order_acquire)) {
			HidNmouseHandle handle{};
			HidNmouseState state{};
			size_t total = 0;
			const bool present = R_SUCCEEDED(hidGetMergedNmouseHandle(&handle)) &&
								 R_SUCCEEDED(hidGetNmouseStates(handle, &state, 1, &total)) && total;
			if (present && state.sampling_number != lastSample) {
				lastSample = state.sampling_number;
				const int x = std::clamp((int)state.x, 0, WIDTH - 1), y = std::clamp((int)state.y, 0, HEIGHT - 1);
				const bool moved = lastX >= 0 && (x != lastX || y != lastY);
				const bool held = (state.buttons & HidMouseButton_Left) != 0;
				const bool wasDown = down_.load(std::memory_order_relaxed);
				if (moved) {
					const uint64_t now = SDL_GetTicks();
					movedAt_.store(now ? now : 1, std::memory_order_relaxed);
				}
				x_.store(x, std::memory_order_relaxed);
				y_.store(y, std::memory_order_relaxed);
				// A click counts only while the cursor shows, so a Joy-Con in hand keeps its shoulder buttons.
				if (held && !wasDown && InUse()) {
					down_.store(true, std::memory_order_relaxed);
					Push(SDL_EVENT_FINGER_DOWN, x, y);
				} else if (!held && wasDown) {
					down_.store(false, std::memory_order_relaxed);
					Push(SDL_EVENT_FINGER_UP, x, y);
				} else if (wasDown && moved) {
					Push(SDL_EVENT_FINGER_MOTION, x, y, (float)(x - lastX) / WIDTH, (float)(y - lastY) / HEIGHT);
				}
				lastX = x;
				lastY = y;
			}
			svcSleepThread(present ? 4'000'000 : 50'000'000);
		}
		hidFinalizeNmouse();
	}

	// While the cursor is in use, L/R/ZL/ZR only click.
	static bool SDLCALL Filter(void *userdata, SDL_Event *event) {
		if (!static_cast<const JoyConMouse *>(userdata)->InUse()) {
			return true;
		}
		if ((event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event->type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
			(event->gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || event->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
			return false;
		}
		if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
			(event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || event->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
			return false;
		}
		return true;
	}

	std::thread thread_;
	std::atomic_bool stop_{false}, down_{false};
	std::atomic_int x_{-1}, y_{-1};
	std::atomic<uint64_t> movedAt_{0};
	SDL_WindowID window_ = 0;
	bool filterSet_ = false;
};

#endif

class Launcher {
public:
	~Launcher();
	explicit Launcher(std::string startError) : startError_(std::move(startError)) {}
	Result Run();

private:
	bool Init();
	void UpdateDefaults();
	bool LoadFonts();
	bool Frame();
	void FollowScreen();
	void Background(uint8_t dim);
	void Waves();
	void Present(const Path &previewGame = {});
	void InitAudio();
	void UpdateGamePreview(const Path &path);
	void Fill(float x, float y, float w, float h, SDL_Color color);
	void Round(float x, float y, float w, float h, float radius, SDL_Color color);
	void InitRoundTexture();
	void ImageFit(SDL_Texture *image, SDL_FRect rect, bool crop);
	SDL_Texture *RemoteImage(const std::string &url);
	void Message(UiText title, UiText text);
	void Flag(GameRegion region, float x, float y);
	void Panel(float x, float y, float w, float h, bool selected = false);
	void Ring(SDL_FRect rect, float radius);
	void Symbol(const char *name, float x, float y, float size, SDL_Color color);
	void Picture(SDL_Texture *image, SDL_FRect rect, float radius, bool crop, bool bottomCorners);
	void Line(SDL_FRect box, UiText value, int size, SDL_Color color, int align = -1, bool scrolls = false, bool strong = false);
	float GlyphWidth(std::string_view button, float height);
	void Glyph(std::string_view button, float x, float y, float height, SDL_Color face, SDL_Color ink);
	SDL_FRect Action(float edge, float centerY, std::string_view button, UiText label, bool primary, int direction = -1);
	void Tile(SDL_FRect rect, const char *icon, SDL_Color color, UiText label, UiText detail, std::optional<bool> on, bool selected);
	float PillWidth(UiText label);
	void Pill(SDL_FRect rect, const char *icon, UiText label, SDL_Color color, bool selected);
	void GameCard(Entry &entry, SDL_FRect rect, bool selected, bool launch);
	void PageHeader(UiText title, UiText detail = {}, UiText context = {});
	SDL_FRect Popup(float width, float height);
	void Status(std::string_view title, std::string_view detail, float progress = -1, std::string_view extra = {});
	void DrawRail(std::string_view page);
	void ChooseScope(bool ownSettings);
	void SettingsPages(Rail pages);
	bool BeginGameConfig(Entry &entry);
	void EndGameConfig(Entry &entry);
	void Gradient(SDL_FRect rect, SDL_Color top, SDL_Color bottom);
	void Text(float x, float y, UiText value, int size = 26, SDL_Color color = {0, 0, 0, 0});
	float TextWidth(UiText value, int size);
	void Footer(UiText value = {});
	void Icon(int kind, float x, float y, float size, SDL_Color color);
	void LoadLibrary();
	void RefreshMetadata();
	bool EnsureGameInfo(Entry &entry, bool requireID = true);
	void UpdateConfigBadge(Entry *entry);
	void MoveLibraryState(const Path &source, const Path &target);
	void ChangeLanguage();
	void FrameGeneration(Entry *entry = nullptr);
	void DisplayLayoutSettings();
	void Shaders();
	void FilterLibrary();
	void DrawLibrary();
	void RenderLibrary();
	void LayoutLibrary();
	SDL_FRect CoverRect(int index) const;
	int RecentMove(int selection, int direction) const;
	int GridPageOf(int index) const;
	bool GridTopRow(int index) const;
	int GridNearestInRow(int selection, int row) const;
	int GridMove(int selection, int direction) const;
	int GridPage(int selection, int direction) const;
	void Cover(Entry &entry, SDL_FRect rect, bool selected, const char *kind);
	SDL_Texture *Artwork(Entry &entry, const char *kind = ".large");
	void DecodeWorker();
	void PumpArtwork();
	void QueueArtwork(Entry &entry, const char *kind);
	void DropArtwork(const std::string &key);
	void InvalidateArtwork(Entry &entry);
	void RetryArtwork();
	bool Poll(SDL_Event *event, bool horizontalStick = false);
	int Navigate(const SDL_Event &event);
	bool Confirm(const SDL_Event &event) const;
	bool Back(const SDL_Event &event) const;
	bool Menu(const SDL_Event &event) const;
	bool Button(const SDL_Event &event, SDL_GamepadButton button, SDL_Keycode key) const;
	void Cards(UiText title, const std::function<std::vector<Card>()> &build);
	std::vector<std::string> Wrap(UiText text, float width, int size);
	void Wrapped(float x, float y, float width, std::string_view text, int size, int maxLines, SDL_Color color);
	int Rows(UiText title, const std::function<std::vector<Row>()> &build, int initial = -1, RowPage page = {});
	bool Ask(UiText title, UiText message, const char *danger = nullptr);
	int Choose(UiText title, const std::vector<std::string> &choices, int initial = 0);
	void Switch(float right, float centerY, float height, bool on, bool enabled, SDL_Color color);
	bool Prompt(UiText title, std::string *value, bool password = false);
	std::string Browse(Path directory, bool folder, bool images = false, bool manage = false);
	void FileManager(Path directory = Path());
	void FileActions(const Path &path);
	bool CopyTree(const Path &source, const Path &target, const std::atomic<bool> &cancel);
	bool DeleteTree(const Path &path, const std::atomic<bool> &cancel);
	void Paste(const Path &directory);
	void EditShare(SwitchStorage::SmbShare share);
	void BatchCovers();
	void Controls(Entry *entry = nullptr);
	void AnalogCalibration();
	void TiltSettings();
	void ControllerProfiles();
	void Savedata(Entry *entry = nullptr);
	void Cheats(Entry &entry);
	void GameContent(Entry &entry);
	void CaptureBinding(int key, bool replace = true, int index = -1);
	void PerGameSettings(Entry &entry);
#if !defined(__SWITCH2__)
	void CreateShortcut(Entry &entry);
	void AppletInstaller();
	bool PickShortcutIcon(Entry &entry, std::string *path);
#endif
	void Settings();
	void AchievementSettings(Entry *entry = nullptr);
	void FirmwareSettings();
	void AdhocServerSettings();
	void TexturePacks(Entry &entry);
	void Compression(Entry &entry);
	void Appearance();
	void Updates();
	void LibrarySettings();
	bool ConnectShare(const SwitchStorage::SmbShare &share);
	void GameFolders();
	void NetworkShares();
	Path StorageLocation(std::string_view title);
	void ToggleGameFolder(const Path &directory);
	bool Number(UiText title, float *value, float minimum, float maximum, float step, float defaultValue,
				const std::function<std::string(float)> &format = {});
	void ConfigSettings(std::string_view section, Entry *entry = nullptr);
	void GameMenu(Entry &entry);
	void CoverSettings(Entry &entry);
	int FinishArtworkPicker(int result);
	int ArtworkPicker(const std::vector<SteamGridDBArtwork> &artwork, bool background, bool icons = false, UiText gameName = {});
	void DownloadArtwork(Entry &entry, bool background);
	void ImportCover(Entry &entry);
	void RefreshXmb();
	void LaunchXMB();
	void LaunchFile(const Path &path);
	void LoadStore();
	void ParseStore();
	void PumpStore();
	void RefreshProducts();
	SDL_FRect ProductRect(int index) const;
	void DrawStore();
	void InstallProduct(int index);
	void ProductPage(int index);
	bool WaitForGameManager();
	void RemoteDiscs();
	void AchievementBrowser(Entry *entry);
	void Leaderboard(uint32_t id, const std::string &title);
	void EditCheats(Entry &entry);
	void Savestates(Entry *entry);
	void GameInformation(Entry &entry);
	void LoadAtlasArt();
	bool Busy(UiText title, const std::function<void(const std::atomic<bool> &)> &work, bool cancelable = true);
	void Save();
	void SaveAppearance();
	void SelectGraphicsBackend(int backend);
	void Sound(int direction);

	SDL_Window *window_ = nullptr;
	SDL_Renderer *renderer_ = nullptr;
#if defined(__SWITCH2__)
	JoyConMouse joyConMouse_;
#endif
	std::array<SDL_Texture *, ROUND_SIZES.size()> roundTextures_{};
	SDL_AudioDeviceID audioDevice_ = 0;
	SDL_AudioStream *audio_ = nullptr;
	SDL_AudioStream *previewStream_ = nullptr;
	BackgroundAudio previewAudio_;
	Path previewPath_;
	std::map<SDL_JoystickID, SDL_Gamepad *> pads_;
	std::vector<std::vector<uint8_t>> fontData_;
	std::unique_ptr<TextEngine> textEngine_;
	std::unordered_map<std::string, float> textWidths_;
	std::unordered_map<std::string, SDL_Texture *> atlasArt_;
	float fontScale_ = 1.f;
	bool plReady_ = false;
	std::unordered_map<std::string, Texture> text_;
	size_t textBytes_ = 0;
	std::unordered_map<std::string, Texture> artwork_;
	size_t artworkBytes_ = 0;
	// Of the grid, in pixels of the screen
	SDL_Point coverSize_{480, 720};
	std::set<std::string> pendingArt_;
	std::unordered_map<std::string, uint64_t> artRevisions_;
	std::deque<Decode> decodeQueue_;
	std::deque<Decode> metadataQueue_;
	std::deque<Pixels> decoded_;
	Pixels uploading_;
	SDL_Texture *uploadTexture_ = nullptr;
	int uploadRow_ = 0;
	std::mutex decodeMutex_;
	std::condition_variable decodeWake_;
	std::thread worker_;
	bool stopWorker_ = false;
	std::atomic<bool> cancelArtwork_{false};
	uint64_t use_ = 0;
	uint64_t libraryGeneration_ = UINT64_MAX;
	uint64_t metadataAt_ = 0;
	std::vector<Entry> games_;
	std::vector<int> visible_;
	std::set<std::string> favorites_;
	std::vector<std::string> recentKeys_;
	IniFile ini_;
	Section *appearance_ = nullptr;
	Path clipboard_;
	bool clipboardCut_ = false;
	std::atomic<uint64_t> transferred_{0};
	std::atomic<float> operationProgress_{-1.f};
	int packerGeneration_ = 0;
	std::mutex progressMutex_;
	std::string progress_;
	std::unique_ptr<SwitchUpdateTask> updateTask_;
	bool updateAtBoot_ = true;
	int startPage_ = 0;
	bool updateAvailable_ = false;
	bool busy_ = false, awake_ = false;
	bool showRegions_ = true;
	std::array<SDL_FRect, TAB_COUNT> tabRects_{};
	// The buttons on the last card drawn.
	SDL_FRect launchRect_{}, menuRect_{};
	Path xmbPath_;
	SDL_Point screen_{};
	Theme theme_ = Theme::WAVES;
	bool animations_ = true;
#if defined(__SWITCH2__)
	bool joyConMouseEnabled_ = true;
#endif
	bool playGamePreview_ = true;
	bool titles_ = true;
	bool badges_ = true;
	bool running_ = true;
	// On the settings button.
	bool settingsFocus_ = false;
	int view_ = VIEW_ALL;
	int selection_ = 0;
	int columns_ = 5;
	int rows_ = 3;
	// Library layout, rebuilt by LayoutLibrary().
	LibraryGrid grid_;
	std::vector<bool> wideCards_;
	std::string search_;
	std::map<std::string, int> rowSelections_;
	// The row a choice list opens from.
	const SDL_FRect *dropdown_ = nullptr;
	// Draws the page that a popup opens over.
	std::function<void()> backdrop_;
	Rail *rail_ = nullptr;
	struct GameConfigState {
		int users = 0;
		bool isNew = false;
		std::string gameSettings, allSettings;
	} gameConfig_;
	std::array<float, TAB_COUNT> tabOpen_{};
	enum class StoreState { CLOSED, LOADING, READY, FAILED } storeState_ = StoreState::CLOSED;
	std::thread storeThread_;
	std::atomic<bool> storeDone_{false};
	std::atomic<bool> cancelStore_{false};
	std::string storeListing_;
	std::string storeLanguage_;
	std::vector<Product> products_;
	int storeSelection_ = 0;
	int installing_ = -1;
	StickNavigation stickNavigation_;
	uint64_t repeatAt_ = 0;
	int repeatDirection_ = 0;
	SDL_Keycode repeatKey_ = 0;
	float touchX_ = 0;
	uint64_t touchAt_ = 0;
	float touchDelta_ = 0;
	std::map<SDL_JoystickID, std::array<bool, 2>> libraryTriggers_;
	int pageDirection_ = 0;
	int tapSelection_ = -1;
	uint64_t tapAt_ = 0;
	bool presentFailureLogged_ = false;
	uint64_t startedAt_ = 0, inputAt_ = 0;
	Result result_;
	std::string startError_;
#if defined(__SWITCH2__)
	// Minus on the game: it starts with a GameShare session
	bool gameShare_ = false;
#endif
};

static std::string SettingLabel(const ConfigSetting *setting) {
	const auto &info = setting->Info();
	if (info.label) {
		return std::string(PlainTranslation(g_i18nrepo.T(info.cat, info.label, info.labelDefault ? info.labelDefault : info.label)));
	}
	return std::string(setting->IniKey());
}

static std::string SectionLabel(std::string_view section) {
	static const std::map<std::string_view, const char *> labels{
		{"CPU", "CPU / Emulation"},
		{"Graphics", "Graphics"},
		{"Textures", "Texture Scaling"},
		{"Performance", "Speed Hacks"},
		{"Speed", "Alternative speed"},
		{"Sound", "Audio"},
		{"SystemParam", "PSP system"},
		{"Network", "Networking"},
		{"DisplayLayout", "Display layout & overlays"},
		{"Shaders", "Post-processing and texture shaders"},
		{"Firmware", "PSP firmware"},
		{"RemoteDiscs", "Remote disc streaming"},
	};
	const auto found = labels.find(section);
	return std::string(Tr(found == labels.end() ? section : std::string_view(found->second)));
}

static bool FetchUrl(const std::string &url, std::string *data, const std::atomic<bool> &cancel, size_t limit = 4 * 1024 * 1024) {
	CURL *curl = curl_easy_init();
	if (!curl) {
		return false;
	}
	struct Transfer {
		std::string *data;
		const std::atomic<bool> *cancel;
		size_t limit;
	} transfer{data, &cancel, limit};
	data->clear();
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 256L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 15L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "PPSSPP-NX/SDL");
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer);
	curl_easy_setopt(
		curl, CURLOPT_XFERINFOFUNCTION,
		+[](void *ptr, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int { return ((Transfer *)ptr)->cancel->load() ? 1 : 0; });
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer);
	curl_easy_setopt(
		curl, CURLOPT_WRITEFUNCTION, +[](char *ptr, size_t size, size_t count, void *userdata) -> size_t {
			auto *transfer = (Transfer *)userdata;
			if (count && size > SIZE_MAX / count) {
				return 0;
			}
			const size_t length = size * count;
			if (transfer->cancel->load() || length > transfer->limit - transfer->data->size()) {
				return 0;
			}
			transfer->data->append(ptr, length);
			return length;
		});
	const CURLcode result = curl_easy_perform(curl);
	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	curl_easy_cleanup(curl);
	return result == CURLE_OK && status == 200 && !cancel.load();
}

void Launcher::LoadStore() {
	storeState_ = StoreState::LOADING;
	storeDone_ = false;
	storeThread_ = std::thread([this] {
		SetCurrentThreadName("LauncherStore");
		SetCurrentThreadAffinity(ThreadAffinityRole::IO);
		if (!FetchUrl("https://store.ppsspp.org/index.json", &storeListing_, cancelStore_)) {
			storeListing_.clear();
		}
		storeDone_ = true;
	});
}

void Launcher::ParseStore() {
	products_.clear();
	storeLanguage_ = g_Config.sLanguageIni;
	storeState_ = StoreState::FAILED;
	json::JsonReader reader(storeListing_.data(), storeListing_.size());
	const JsonNode *entries = reader.ok() && reader.root() ? reader.root().getArray("entries") : nullptr;
	if (!entries) {
		return;
	}
	const auto resolveUrl = [](const std::string &url) {
		if (url.empty() || startsWith(url, "https://") || startsWith(url, "http://")) {
			return url;
		}
		return "https://store.ppsspp.org/" + (url[0] == '/' ? url.substr(1) : url);
	};
	for (const auto *node : entries->value) {
		json::JsonGet item = node->value;
		const auto translated = [&](const char *key) {
			json::JsonGet lang = item.getDict(storeLanguage_.c_str());
			if (!lang || !lang.hasChild(key, JSON_STRING)) {
				lang = item.getDict("en_US");
			}
			return std::string(lang ? lang.getStringOr(key, "") : "");
		};
		Product product;
		product.file = item.getStringOr("file", "");
		if (product.file.empty() || HasParentDirComponent(product.file) || product.file.find_first_of("/:\\") != std::string::npos) {
			continue;
		}
		product.name = translated("name");
		if (product.name.empty()) {
			product.name = product.file;
		}
		product.description = translated("description");
		product.author = ReplaceAll(item.getStringOr("author", ""), "&&", "&");
		product.download = resolveUrl(item.getStringOr("download-url", ""));
		if (product.download.empty()) {
			product.download = "https://store.ppsspp.org/files/" + product.file + ".zip";
		}
		product.icon = resolveUrl(item.getStringOr("icon-url", ""));
		product.license = item.getStringOr("license", "");
		product.website = item.getStringOr("website-url", "");
		product.size = (uint64_t)std::max(0, item.getInt("size", 0));
		products_.push_back(std::move(product));
	}
	if (!products_.empty()) {
		storeState_ = StoreState::READY;
	}
	storeSelection_ = std::clamp(storeSelection_, 0, std::max(0, (int)products_.size() - 1));
	RefreshProducts();
}

void Launcher::PumpStore() {
	if (storeState_ == StoreState::CLOSED) {
		LoadStore();
	} else if (storeState_ == StoreState::LOADING && storeDone_) {
		storeThread_.join();
		ParseStore();
	} else if (storeState_ == StoreState::READY && storeLanguage_ != g_Config.sLanguageIni) {
		ParseStore();
	}
}

void Launcher::RefreshProducts() {
	for (Product &product : products_) {
		product.installed = g_GameManager.IsGameInstalled(product.file);
	}
}

SDL_FRect Launcher::ProductRect(int index) const {
	const int cell = index % (STORE_COLUMNS * STORE_ROWS);
	return {MARGIN + cell % STORE_COLUMNS * 237.f, 106.f + cell / STORE_COLUMNS * 162, 212, 120};
}

void Launcher::DrawStore() {
	PumpStore();
	launchRect_ = menuRect_ = {};
	if (storeState_ != StoreState::READY) {
		const bool failed = storeState_ == StoreState::FAILED;
		Line({MARGIN, HEIGHT / 2 - 90, WIDTH - MARGIN * 2, 44}, failed ? "Homebrew store" : "Loading homebrew store", 32, INK, 0, false, true);
		if (failed) {
			Line({MARGIN, HEIGHT / 2 - 36, WIDTH - MARGIN * 2, 30}, "Could not load the catalog. Check your network connection.", 20, SOFT, 0);
			Panel(EMPTY_BUTTON.x, EMPTY_BUTTON.y, EMPTY_BUTTON.w, EMPTY_BUTTON.h, !settingsFocus_);
			Line(EMPTY_BUTTON, "Retry", 20, INK, 0);
		}
		return;
	}
	constexpr int perPage = STORE_COLUMNS * STORE_ROWS;
	const int count = (int)products_.size(), page = storeSelection_ / perPage, pages = (count + perPage - 1) / perPage;
	for (int i = page * perPage; i < std::min(count, (page + 1) * perPage); ++i) {
		const Product &product = products_[i];
		const SDL_FRect rect = ProductRect(i);
		const bool selected = i == storeSelection_ && !settingsFocus_;
		if (selected) {
			Ring(rect, 14);
		}
		Round(rect.x, rect.y, rect.w, rect.h, 14, {22, 32, 52, 255});
		if (SDL_Texture *icon = RemoteImage(product.icon)) {
			SDL_SetTextureAlphaMod(icon, 255);
			Picture(icon, rect, 14, false, true);
		} else {
			Symbol("I_QM_GRID", rect.x + rect.w / 2, rect.y + rect.h / 2, 40, SOFT);
		}
		if (product.installed && i != installing_) {
			const float width = TextWidth("Installed", 15) + 20;
			Round(rect.x + rect.w - width - 7, rect.y + 7, width, 24, 12, {8, 14, 26, 225});
			Line({rect.x + rect.w - width - 7, rect.y + 7, width, 24}, "Installed", 15, SdlColor(SwitchUI::GOOD), 0);
		}
		Line({rect.x, rect.y + rect.h + 3, rect.w, 28}, product.name, 17, selected ? INK : SOFT, 0, selected);
	}
	if (pages > 1) {
		const float track = 282, thumb = std::max(24.f, track / pages);
		Round(WIDTH - MARGIN + 16, 106 + (track - thumb) * page / (pages - 1), 4, thumb, 2, ACCENT);
	}

	const Product &product = products_[storeSelection_];
	constexpr float top = 440, height = 194, inset = 24;
	Panel(MARGIN, top, WIDTH - MARGIN * 2, height);
	std::string details = product.author;
	for (const std::string &detail : {NiceSizeFormat(product.size), product.license}) {
		if (!detail.empty()) {
			details += (details.empty() ? "" : "   ·   ") + detail;
		}
	}
	const float room = WIDTH - MARGIN * 2 - inset * 2, nameWidth = std::min(TextWidth(product.name, 25) + 2, room * .6f);
	Line({MARGIN + inset, top + 14, nameWidth, 40}, product.name, 25, INK, -1, true, true);
	Line({MARGIN + inset + nameWidth + 16, top + 18, room - nameWidth - 16, 36}, details, 17, SOFT, -1, true);
	Wrapped(MARGIN + inset, top + 58, room, product.description, 17, 2, SOFT);
	const float middle = top + height - 43;
	if (installing_ >= 0) {
		const float progress = std::clamp(g_GameManager.GetState() == GameManagerState::DOWNLOADING
											  ? g_GameManager.DownloadProgress()
											  : g_GameManager.GetCurrentInstallProgressPercentage(), 0.f, 1.f);
		Round(MARGIN + inset, middle - 6, room, 12, 6, SWITCH_OFF);
		Round(MARGIN + inset, middle - 6, std::max(12.f, room * progress), 12, 6, ACCENT);
		return;
	}
	const char *label = product.installed ? "Launch" : "Install";
	launchRect_ = Action(MARGIN + inset, middle, "A", label, !settingsFocus_, 1);
	menuRect_ = Action(launchRect_.x + launchRect_.w + 10, middle, "Y", "Details", false, 1);
}

// Draws the current tab until the download or (un)installation ends. False if the download failed.
bool Launcher::WaitForGameManager() {
	bool downloaded = false;
	while (Frame() && g_GameManager.GetState() != GameManagerState::IDLE) {
		downloaded = downloaded || g_GameManager.GetState() == GameManagerState::INSTALLING;
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event) && g_GameManager.CancelDownload()) {
				downloaded = true;
			}
		}
		RenderLibrary();
	}
	repeatDirection_ = 0;
	SwitchLibrary::RequestScan();
	return downloaded;
}

void Launcher::InstallProduct(int index) {
	const Product product = products_[index];
	if (g_GameManager.GetState() != GameManagerState::IDLE) {
		Message("Another operation is active", "Please wait...");
		return;
	}
	g_GameManager.ResetInstallError();
	if (!g_GameManager.DownloadAndInstall(product.download)) {
		Message("Installation failed", product.name);
		return;
	}
	installing_ = index;
	const bool downloaded = WaitForGameManager();
	installing_ = -1;
	RefreshProducts();
	const auto error = g_GameManager.GetInstallError();
	if (!error.empty()) {
		Message("Installation failed", error);
	} else if (!downloaded) {
		Message("Installation failed", "Check your network connection.");
	}
}

void Launcher::ProductPage(int index) {
	const Product product = products_[index];
	bool changed = false;
	RowPage page;
	page.eyebrow = "Homebrew store";
	page.imageUrl = product.icon;
	page.close = [&] { return changed; };
	Rows(product.name,
		 [&] {
			 std::vector<Row> rows;
			 if (product.installed) {
				 rows.push_back({"Launch", ">", [&](int) {
									 LaunchFile(GetSysDirectory(DIRECTORY_GAME) / product.file);
									 changed = true;
								 }});
			 }
			 rows.push_back({product.installed ? "Reinstall" : "Install", ">", [&, index](int) {
								 if (!product.installed || Ask("Replace existing files?", product.name)) {
									 InstallProduct(index);
									 changed = true;
								 }
							 }});
			 if (product.installed) {
				 rows.push_back({"Uninstall", ">", [&, index](int) {
									 if (!Ask("Permanently delete game?", product.name, "Delete")) {
										 return;
									 }
									 if (!g_GameManager.UninstallGameOnThread(product.file)) {
										 Message("Could not delete game", product.name);
										 return;
									 }
									 installing_ = index;
									 WaitForGameManager();
									 installing_ = -1;
									 RefreshProducts();
									 changed = true;
								 }});
			 }
			 rows.push_back({"Description", ">", [&](int) { Message(product.name, product.description); }});
			 rows.push_back({"Author", product.author});
			 rows.push_back({"Download size", NiceSizeFormat(product.size)});
			 rows.push_back({"License", product.license});
			 rows.push_back({"Website", product.website});
			 return rows;
		 },
		 0, page);
}

void Launcher::RemoteDiscs() {
	Rows("Remote disc streaming", [&] {
		const bool sharing = !WebServerStopped(WebServerFlags::DISCS);
		return std::vector<Row>{
			{"Browse Games", ">",
			 [&](int) {
				 std::vector<std::pair<std::string, int>> candidates;
				 if (!g_Config.sLastRemoteISOServer.empty()) {
					 candidates.emplace_back(g_Config.sLastRemoteISOServer, g_Config.iLastRemoteISOPort);
				 }
				 std::string host;
				 int port = 0;
				 std::string url;
				 bool found = false;
				 Busy("Looking for shared games", [&](const auto &cancel) {
					 if (!g_Config.bRemoteISOManual) {
						 std::string peers;
						 if (FetchUrl("http://report.ppsspp.org/match/list", &peers, cancel)) {
							 json::JsonReader reader(peers.data(), peers.size());
							 if (reader.ok() && reader.rootArray().getTag() == JSON_ARRAY) {
								 for (const auto *node : reader.rootArray()) {
									 json::JsonGet peer = node->value;
									 candidates.emplace_back(peer.getStringOr("ip", ""), peer.getInt("p", 0));
								 }
							 }
						 }
					 }
					 for (const auto &candidate : candidates) {
						 if (cancel || candidate.first.empty() || candidate.second < 1 || candidate.second > 65535) {
							 continue;
						 }
						 const std::string subdir = g_Config.bRemoteISOManual ? g_Config.sRemoteISOSubdir : "/";
						 const std::string path = subdir.empty() || subdir[0] != '/' ? "/" + subdir : subdir;
						 const std::string address =
							 StringFromFormat("http://%s:%d%s", candidate.first.c_str(), candidate.second, path.c_str());
						 std::string response;
						 if (FetchUrl(address, &response, cancel)) {
							 host = candidate.first;
							 port = candidate.second;
							 url = address;
							 found = true;
							 break;
						 }
					 }
				 });
				 if (!found) {
					 Message("No server found", "Start Share Games on another PPSSPP device, or configure the server manually.");
					 return;
				 }
				 g_Config.sLastRemoteISOServer = host;
				 g_Config.iLastRemoteISOPort = port;
				 PathBrowser browser;
				 Path current(url);
				 for (;;) {
					 browser.SetPath(current);
					 while (Frame() && !browser.IsListingReady()) {
						 SDL_Event event{};
						 while (Poll(&event)) {
							 if (Back(event)) {
								 return;
							 }
						 }
						 Status(Tr("Loading..."), {});
						 Footer("B  Cancel");
						 Present();
					 }
					 std::vector<File::FileInfo> files;
					 browser.GetListing(files, "iso:cso:chd:pbp:elf:prx:ppst:");
					 std::vector<Row> rows;
					 if (current != Path(url) && current.CanNavigateUp()) {
						 rows.push_back({"Parent folder", ".."});
					 }
					 const int offset = (int)rows.size();
					 for (const auto &file : files) {
						 rows.push_back({file.name, file.isDirectory ? ">" : ""});
					 }
					 const int selected = Rows(current.ToVisualString(), [&] { return rows; });
					 if (selected < 0) {
						 break;
					 }
					 if (selected < offset) {
						 current = current.NavigateUp();
						 continue;
					 }
					 const auto &file = files[selected - offset];
					 if (file.isDirectory) {
						 current = file.fullName;
					 } else {
						 LaunchFile(file.fullName);
						 return;
					 }
				 }
			 }},
			{sharing ? "Stop Sharing" : "Share Games (Server)", ">",
			 [&, sharing](int) {
				 if (sharing) {
					 StopWebServer(WebServerFlags::DISCS);
				 } else {
					 StartWebServer(WebServerFlags::DISCS);
				 }
			 }},
			{"Share at startup", Toggle{g_Config.bRemoteShareOnStartup},
			 [&](int) { g_Config.bRemoteShareOnStartup = !g_Config.bRemoteShareOnStartup; }},
			{"Shared files", Stepped(g_Config.iRemoteISOShareType == (int)RemoteISOShareType::RECENT ? "Recent games" : "Selected folder"),
			 [&](int) {
				 g_Config.iRemoteISOShareType = g_Config.iRemoteISOShareType == (int)RemoteISOShareType::RECENT
													? (int)RemoteISOShareType::LOCAL_FOLDER
													: (int)RemoteISOShareType::RECENT;
			 }},
			{"Shared folder", g_Config.sRemoteISOSharedDir,
			 [&](int) {
				 const std::string folder = Browse(Path(), true);
				 if (!folder.empty()) {
					 g_Config.sRemoteISOSharedDir = folder;
				 }
			 }},
			{"Manual connection", Toggle{g_Config.bRemoteISOManual},
			 [&](int) { g_Config.bRemoteISOManual = !g_Config.bRemoteISOManual; }},
			{"Server address", g_Config.sLastRemoteISOServer, [&](int) { Prompt("Server address", &g_Config.sLastRemoteISOServer); }},
			{"Server port", StringFromInt(g_Config.iLastRemoteISOPort),
			 [&](int) {
				 std::string value = StringFromInt(g_Config.iLastRemoteISOPort);
				 int port = 0;
				 if (Prompt("Server port", &value) && TryParse(value, &port) && port >= 1 && port <= 65535) {
					 g_Config.iLastRemoteISOPort = port;
				 }
			 }},
			{"Server subfolder", g_Config.sRemoteISOSubdir, [&](int) { Prompt("Server subfolder", &g_Config.sRemoteISOSubdir); }},
			{"Local Server Port", StringFromInt(g_Config.iRemoteISOPort),
			 [&](int) {
				 if (WebServerStopped(WebServerFlags::DISCS)) {
					 std::string value = StringFromInt(g_Config.iRemoteISOPort);
					 int port = 0;
					 if (Prompt("Local Server Port", &value) && TryParse(value, &port) && port >= 1 && port <= 65535) {
						 g_Config.iRemoteISOPort = port;
					 }
				 }
			 }},
		};
	});
}

void Launcher::LoadAtlasArt() {
	auto upload = [&](const char *name, const void *pixels, int width, int height) {
		SDL_Texture *texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, width, height);
		if (texture) {
			SDL_UpdateTexture(texture, nullptr, pixels, width * 4);
			SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
			atlasArt_[name] = texture;
		}
	};
	Image logo;
	if (RasterizeSVGImage("ui_images/images.svg", "I_LOGO", fontScale_, &logo)) {
		upload("I_LOGO", logo.data(), logo.width(), logo.height());
	} else {
		ERROR_LOG(Log::System, "Could not load the PPSSPP logo");
	}
	for (const auto &[name, path] : {std::pair{"I_BG", "ui_images/bg.png"}, {"I_APP", "launcher/icon.jpg"}}) {
		size_t size = 0;
		const std::unique_ptr<uint8_t[]> file(g_VFS.ReadFile(path, &size));
		int width = 0, height = 0;
		uint8_t *pixels = file ? DecodeArtwork(std::string((const char *)file.get(), size), &width, &height) : nullptr;
		if (pixels) {
			upload(name, pixels, width, height);
			free(pixels);
		}
	}
}

void Launcher::GameInformation(Entry &entry) {
	if (!EnsureGameInfo(entry, false)) {
		return;
	}
	const auto flags = GameInfoFlags::SIZE | GameInfoFlags::UNCOMPRESSED_SIZE | GameInfoFlags::SAVEDATA_SIZE;
	entry.info = InfoNow(entry.path, flags);
	Busy("Reading game information", [&](const auto &) { entry.info->WaitUntilReady(flags); }, false);
	std::vector<Row> rows;
	const std::string title = entry.info->GetTitle();
	{
		std::lock_guard<std::mutex> lock(entry.info->lock);
		rows = {{"Name", title},
				{"Game ID", entry.info->id},
				{"Version", entry.info->id_version},
				{"Game file", entry.path.ToVisualString()},
				{"File size", NiceSizeFormat(entry.info->gameSizeOnDisk)},
				{"Uncompressed", NiceSizeFormat(entry.info->gameSizeUncompressed)},
				{"SaveData", NiceSizeFormat(entry.info->saveDataSize)},
				{"Installed data", NiceSizeFormat(entry.info->installDataSize)}};
	}
	Rows("Game information", [&] { return rows; }, -1, {&entry});
}

void Launcher::Savestates(Entry *entry) {
	Cards("Save states", [&] {
		std::vector<Card> cards;
		for (const auto &file : FolderEntries(GetSysDirectory(DIRECTORY_SAVESTATE))) {
			if (file.isDirectory || file.fullName.GetFileExtension() != ".ppst" ||
				(entry && !entry->id.empty() && file.name.rfind(entry->id, 0) != 0)) {
				continue;
			}
			Card card;
			card.title = file.name;
			card.subtitle = NiceSizeFormat(file.size);
			card.icon.info = g_gameInfoCache->GetInfo(nullptr, file.fullName, GameInfoFlags::PARAM_SFO | GameInfoFlags::SIZE);
			if (card.icon.info->Ready(GameInfoFlags::PARAM_SFO | GameInfoFlags::SIZE)) {
				card.title = card.icon.info->GetTitle();
				std::lock_guard<std::mutex> guard(card.icon.info->lock);
				card.metadata = file.name + "\n" + card.icon.info->GetMTime();
			}
			card.image = file.fullName.WithReplacedExtension(".jpg").ToString();
			card.open = [&, path = file.fullName] {
				const int action =
					Rows("Save states", [] { return std::vector<Row>{{"Launch", ">"}, {"Export / back up", ">"}, {"Delete", ">"}}; });
				if (action == 0) {
					LaunchFile(path);
				} else if (action == 1) {
					const std::string folder = Browse(Path(), true);
					if (!folder.empty()) {
						clipboard_ = path;
						clipboardCut_ = false;
						Paste(Path(folder));
					}
				} else if (action == 2 && Ask("Permanently delete?", path.ToVisualString(), "Delete")) {
					File::Delete(path);
					for (const Path &companion : SaveState::GetCompanionFilePaths(path)) {
						File::Delete(companion);
					}
				}
			};
			cards.push_back(std::move(card));
		}
		return cards;
	});
}

void Launcher::EditCheats(Entry &entry) {
	if (!EnsureGameInfo(entry)) {
		return;
	}
	CWCheatEngine engine(entry.id);
	engine.CreateCheatFile();
	// The number of lines, -1 after an error
	auto import = [&](const Path &database) {
		int count = 0;
		bool ok = false;
		Busy("Import Cheats", [&](const auto &) { ok = ImportCheatsFromDatabase(database, entry.id, engine.CheatFilename(), &count); }, false);
		g_Config.bReloadCheats = true;
		if (!ok) {
			Message("Import Cheats", "Could not import cheats for this game.");
		}
		return ok ? count : -1;
	};
	Rows("Cheat database", [&] {
		return std::vector<Row>{
			{"Import Cheats", ">",
			 [&](int) {
				 const int count = import(GetSysDirectory(DIRECTORY_CHEATS) / "cheat.db");
				 if (count >= 0) {
					 Message("Import Cheats", StringFromFormat(Tr("Imported %d cheat lines").data(), count));
				 }
			 }},
			{"Import cheat file", ">",
			 [&](int) {
				 const std::string file = Browse(GetSysDirectory(DIRECTORY_CHEATS), false);
				 if (file.empty()) {
					 return;
				 }
				 import(Path(file));
			 }},
			{"Edit Cheat File", ">",
			 [&](int) {
				 std::string contents;
				 if (!File::ReadTextFileToString(engine.CheatFilename(), &contents)) {
					 return;
				 }
				 std::vector<std::string> lines;
				 SplitString(contents, '\n', lines);
				 Rows("Edit Cheat File", [&] {
					 std::vector<Row> rows;
					 for (size_t i = 0; i < lines.size(); ++i) {
						 rows.push_back({StringFromInt((int)i + 1), lines[i], [&, i](int) { Prompt("Edit cheat line", &lines[i]); }});
					 }
					 rows.push_back({"Add line", "+", [&](int) {
										 std::string line;
										 if (Prompt("Cheat line", &line)) {
											 lines.push_back(line);
										 }
									 }});
					 return rows;
				 });
				 std::string updated;
				 for (const auto &line : lines) {
					 updated += line + "\n";
				 }
				 if (updated != contents && Ask("Save cheat file?", entry.title)) {
					 if (!ReplaceFile(engine.CheatFilename(), updated)) {
						 Message("Could not save cheat", entry.title);
					 }
					 g_Config.bReloadCheats = true;
				 }
			 }},
			{"Download cheat database", ">",
			 [&](int) {
				 std::string data;
				 bool ok = false;
				 Busy("Downloading cheat database", [&](const auto &cancel) {
					 ok = FetchUrl("https://raw.githubusercontent.com/Saramagrean/CWCheat-Database-Plus-/master/cheat.db", &data, cancel,
								   32 * 1024 * 1024);
				 });
				 const Path path = GetSysDirectory(DIRECTORY_CHEATS) / "cheat.db";
				 if (!ok || data.find("_S ") == std::string::npos || data.find("_G ") == std::string::npos) {
					 Message("Download failed", "No valid cheat database was received.");
					 return;
				 }
				 if (File::Exists(path) && !Ask("Replace cheat database?", path.ToVisualString())) {
					 return;
				 }
				 if (!ReplaceFile(path, data)) {
					 Message("Download failed", path.ToVisualString());
				 }
			 }},
		};
	});
}

void Launcher::Leaderboard(uint32_t id, const std::string &title) {
	uint32_t first = 1;
	bool aroundUser = false;
	while (Frame()) {
		struct State {
			bool done = false;
			uint32_t total = 0;
			std::string error;
			std::vector<Row> rows;
		} state;
		auto callback = +[](int result, const char *error, rc_client_leaderboard_entry_list_t *list, rc_client_t *, void *userdata) {
			auto *state = (State *)userdata;
			if (error) {
				state->error = error;
			}
			if (list) {
				state->total = list->total_entries;
				for (uint32_t i = 0; i < list->num_entries; ++i) {
					const auto &entry = list->entries[i];
					state->rows.push_back({StringFromFormat("%u. %s", entry.rank, entry.user ? entry.user : ""), entry.display});
				}
				rc_client_destroy_leaderboard_entry_list(list);
			}
			state->done = true;
		};
		rc_client_t *client = Achievements::GetClient();
		auto *request = aroundUser ? rc_client_begin_fetch_leaderboard_entries_around_user(client, id, 25, callback, &state)
								   : rc_client_begin_fetch_leaderboard_entries(client, id, first, 25, callback, &state);
		if (!request && !state.done) {
			Message(title, "Could not load leaderboard scores.");
			return;
		}
		bool cancelled = false;
		while (Frame() && !state.done && !cancelled) {
			SDL_Event event{};
			while (Poll(&event)) {
				if (Back(event)) {
					cancelled = true;
				}
			}
			Status(Tr("Loading..."), {});
			Footer("B  Cancel");
			Present();
		}
		if (!state.done) {
			rc_client_abort_async(client, request);
			return;
		}
		if (!state.error.empty()) {
			Message(title, state.error);
			return;
		}
		const int scores = (int)state.rows.size();
		state.rows.push_back({"Around my score", ""});
		state.rows.push_back({"Previous page", ""});
		state.rows.push_back({"Next page", ""});
		const int choice = Rows(title, [&] { return state.rows; });
		if (choice < 0 || choice < scores) {
			return;
		}
		if (choice == scores) {
			aroundUser = true;
		} else if (choice == scores + 1) {
			aroundUser = false;
			first = first > 25 ? first - 25 : 1;
		} else {
			aroundUser = false;
			if (first + 25 <= state.total) {
				first += 25;
			}
		}
	}
}

void Launcher::AchievementBrowser(Entry *entry) {
	if (!entry) {
		std::vector<Row> rows;
		for (const auto &game : games_) {
			rows.push_back({game.title, ""});
		}
		const int selected = Rows("Choose game", [&] { return rows; });
		if (selected >= 0) {
			AchievementBrowser(&games_[selected]);
		}
		return;
	}
	if (!EnsureGameInfo(*entry) || !Achievements::IsLoggedIn()) {
		Message("Achievements", "Log in to RetroAchievements first.");
		return;
	}
	const auto loader = entry->info->GetFileLoader();
	Achievements::SetGame(entry->path, entry->info->fileType, loader.get());
	while (Frame() && Achievements::IsBlockingExecution()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				Achievements::UnloadGame();
				return;
			}
		}
		Status(Tr("Loading..."), {});
		Footer("B  Cancel");
		Present();
	}
	rc_client_t *client = Achievements::GetClient();
	if (!client) {
		return;
	}
	Rows("Achievements and leaderboards", [&] {
		return std::vector<Row>{
			{"Achievements", ">",
			 [&](int) {
				 auto *list = rc_client_create_achievement_list(client, RC_CLIENT_ACHIEVEMENT_CATEGORY_PROMOTED_AND_UNPROMOTED,
																RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
				 std::vector<Row> rows;
				 if (list) {
					 for (uint32_t b = 0; b < list->num_buckets; ++b) {
						 for (uint32_t i = 0; i < list->buckets[b].num_achievements; ++i) {
							 const auto *achievement = list->buckets[b].achievements[i];
							 const std::string title = achievement->title, detail = achievement->description;
							 rows.push_back({title,
											 StringFromFormat("%u pts - %s", achievement->points,
															  std::string(Tr(achievement->unlocked ? "Unlocked" : "Locked")).c_str()),
											 [this, title, detail](int) { Message(title, detail); }});
						 }
					 }
					 rc_client_destroy_achievement_list(list);
				 }
				 if (rows.empty()) {
					 rows.push_back({"No achievements available", "", {}, {}, false});
				 }
				 Rows("Achievements", [&] { return rows; });
			 }},
			{"Leaderboards", ">",
			 [&](int) {
				 auto *list = rc_client_create_leaderboard_list(client, RC_CLIENT_LEADERBOARD_LIST_GROUPING_NONE);
				 std::vector<Row> rows;
				 if (list) {
					 for (uint32_t b = 0; b < list->num_buckets; ++b) {
						 for (uint32_t i = 0; i < list->buckets[b].num_leaderboards; ++i) {
							 const auto *board = list->buckets[b].leaderboards[i];
							 const std::string title = board->title;
							 rows.push_back({title, "", [this, title, id = board->id](int) { Leaderboard(id, title); }});
						 }
					 }
					 rc_client_destroy_leaderboard_list(list);
				 }
				 if (rows.empty()) {
					 rows.push_back({"No leaderboards available", "", {}, {}, false});
				 }
				 Rows("Leaderboards", [&] { return rows; });
			 }},
		};
	});
	Achievements::UnloadGame();
}

// After a change of the firmware. (The open pages can hold an entry of the library, so that loads again when they are closed.)
void Launcher::RefreshXmb() {
	xmbPath_ = GetVSHBootPath();
	libraryGeneration_ = UINT64_MAX;
}

void Launcher::LaunchXMB() {
	xmbPath_ = GetVSHBootPath();
	if (xmbPath_.empty()) {
		Message("PSP XMB", "Install a PSP firmware update (any official version) to launch the PSP XMB.");
		FirmwareSettings();
		return;
	}
	LaunchFile(xmbPath_);
}

void Launcher::LaunchFile(const Path &path) {
	for (const auto &share : SwitchLibrary::GetSmbShares()) {
		if (startsWith(path.ToString(), SwitchStorage::SmbRootPath(share.id)) && !ConnectShare(share)) {
			return;
		}
	}
	if (!File::Exists(path)) {
		Message("Error loading file", path.ToVisualString());
		return;
	}
	const std::string extension = Lower(path.GetFileExtension());
	if (extension == ".zip" || extension == ".7z" || extension == ".pkg") {
		if (!Ask("Install content", path.GetFilename())) {
			return;
		}
		g_GameManager.ResetInstallError();
		bool started = false;
		if (extension == ".pkg") {
			started = g_GameManager.InstallPkgOnThread(path, false);
		} else {
			ZipFileTask task{};
			task.url = path;
			task.fileName = path;
			task.destination = path.NavigateUp();
			task.deleteAfter = false;
			if (extension == ".7z") {
				task.zipFileInfo.emplace();
				if (std::unique_ptr<SevenZipFileReader> archive{SevenZipFileReader::Create(path, "")}) {
					DetectArchiveContents(archive.get(), &*task.zipFileInfo);
				}
			}
			started = g_GameManager.InstallZipOnThread(task);
		}
		if (!started) {
			Message("Another operation is active", "Wait for the current compression or installation to finish.");
			return;
		}
		while (Frame() && g_GameManager.GetState() != GameManagerState::IDLE) {
			SDL_Event event{};
			while (Poll(&event)) {
			}
			const float progress = g_GameManager.GetCurrentInstallProgressPercentage();
			Status(Tr("Installing content..."), StringFromFormat("%.1f%%", progress * 100.f), progress);
			Footer("Please wait...");
			Present();
		}
		const std::string error = g_GameManager.GetInstallError();
		if (!error.empty()) {
			Message("Installation failed", error);
		}
		SwitchLibrary::RequestScan();
		return;
	}
	Entry entry;
	entry.path = path;
	entry.key = ArtKey(path);
	entry.title = path.GetFilename();
	if (!EnsureGameInfo(entry, false)) {
		return;
	}
	if (entry.info->fileType == IdentifiedFileType::PSP_SAVEDATA_DIRECTORY) {
		Savedata(&entry);
		return;
	}
	if (entry.ps1) {
		if (!Memory::CanCreateMESpace()) {
			Message(entry.title, "PS1NoMediaEngine");
			return;
		}
		const std::string problem = PS1FirmwareProblem();
		if (!problem.empty()) {
			Message(entry.title, problem);
			FirmwareSettings();
			return;
		}
	}
	if (entry.id == "MSTKUPDATE") {
		if (!Ask("Install firmware?", entry.title)) {
			return;
		}
		bool ok = false;
		std::string error;
		PSARUnpackStats stats;
		PSARUnpackOptions options;
		options.model = EmulatedModelGeneration();
		const Path updater = entry.info->fileType == IdentifiedFileType::PSP_PBP_DIRECTORY ? path / "EBOOT.PBP" : path;
		Busy(
			"Installing PSP firmware",
			[&](const auto &) { ok = InstallFirmware(updater, GetSysDirectory(DIRECTORY_NAND), options, &stats, &error); }, false);
		if (!ok) {
			Message("Firmware installation failed", error);
			return;
		}
		g_BackgroundAudio.SFX().ReloadSamples();
		RefreshXmb();
		if (xmbPath_.empty()) {
			Message("Firmware installed", stats.firmwareVersion);
		} else if (Ask("Firmware installed", stats.firmwareVersion + "\n\n" + std::string(Tr("Launch the PSP XMB now?")))) {
			LaunchXMB();
		}
		return;
	}
	if (equalsNoCase(path.GetFilename(), "vshmain.prx")) {
		InstalledFirmwareInfo fw;
		ReadInstalledFirmwareInfo(GetSysDirectory(DIRECTORY_NAND), &fw, false);
		if (!InstalledFirmwareFitsModel(fw, g_Config.iPSPModel)) {
			const std::string detail = ApplySafeSubstitutions(Tr("FirmwareOtherModel"), fw.version);
			if (!Ask("Launch PSP XMB anyway?", detail)) {
				return;
			}
		}
		result_ = {Action::Launch, path.ToString()};
		return;
	}
	if (entry.info->fileType == IdentifiedFileType::PSP_UMD_VIDEO_ISO || entry.info->fileType == IdentifiedFileType::PSP_ISO) {
		const auto loader = entry.info->GetFileLoader();
		if (loader && (DetectUmdDiscType(loader.get()) & PSP_UMD_TYPE_VIDEO)) {
			const Path vsh = GetUmdVideoVSHPath();
			if (vsh.empty()) {
				Message("UMD video", "Install firmware with UMD video support to play this disc.");
				return;
			}
			const int action = UmdHasBootableGame(loader.get())
								   ? Rows("Game and video disc", [] { return std::vector<Row>{{"Play game", ">"}, {"Watch video", ">"}}; })
								   : 1;
			if (action < 0) {
				return;
			}
			if (action == 1) {
				result_ = {Action::Launch, vsh.ToString(), path.ToString(), false};
				return;
			}
		}
	}
	result_ = {Action::Launch, path.ToString()};
}

Launcher::~Launcher() {
	SwitchLibrary::Stop();
	appletSetMediaPlaybackState(false);
#if defined(__SWITCH2__)
	joyConMouse_.Stop();
#endif
	{
		std::lock_guard<std::mutex> guard(decodeMutex_);
		stopWorker_ = true;
		cancelArtwork_ = true;
		decodeQueue_.clear();
		metadataQueue_.clear();
	}
	decodeWake_.notify_all();
	if (worker_.joinable()) {
		worker_.join();
	}
	cancelStore_ = true;
	if (storeThread_.joinable()) {
		storeThread_.join();
	}
	SDL_DestroyTexture(uploadTexture_);
	for (SDL_Texture *texture : roundTextures_) {
		SDL_DestroyTexture(texture);
	}
	for (auto &[key, texture] : artwork_) {
		SDL_DestroyTexture(texture.texture);
	}
	for (auto &[key, texture] : text_) {
		SDL_DestroyTexture(texture.texture);
	}
	for (auto &[id, pad] : pads_) {
		SDL_CloseGamepad(pad);
	}
	for (const auto &[name, texture] : atlasArt_) {
		SDL_DestroyTexture(texture);
	}
	textEngine_.reset();
	SDL_DestroyAudioStream(previewStream_);
	SDL_DestroyAudioStream(audio_);
	if (audioDevice_) {
		SDL_CloseAudioDevice(audioDevice_);
	}
	SDL_DestroyRenderer(renderer_);
	SDL_DestroyWindow(window_);
	if (plReady_) {
		plExit();
	}
}

bool Launcher::Init() {
	screen_ = ScreenSize();
	File::CreateFullPath(Path(ART_DIRECTORY));
	LoadLauncherConfig(ini_);
	appearance_ = ini_.GetOrCreateSection("Launcher");
	const Path homebrew = GetSysDirectory(DIRECTORY_GAME);
	std::string previousHomebrew;
	appearance_->Get("HomebrewDirectory", &previousHomebrew);
	if (previousHomebrew != homebrew.ToString()) {
		File::CreateFullPath(homebrew);
		SwitchLibrary::AddSource(homebrew);
		appearance_->Set("HomebrewDirectory", homebrew.ToString());
	}
	UpdateDefaults();
	std::string theme;
	bool classic = false;
	if (appearance_->Get("Theme", &theme)) {
		const auto key = std::find(std::begin(THEME_KEYS), std::end(THEME_KEYS), theme);
		theme_ = key != std::end(THEME_KEYS) ? (Theme)(key - std::begin(THEME_KEYS)) : Theme::WAVES;
	} else if (appearance_->Get("Classic", &classic) && classic) {
		theme_ = Theme::CLASSIC;
	}
	appearance_->Get("Animations", &animations_);
#if defined(__SWITCH2__)
	appearance_->Get("JoyConMouse", &joyConMouseEnabled_);
#endif
	appearance_->Get("PlayGamePreview", &playGamePreview_);
	appearance_->Get("ShowTitles", &titles_);
	appearance_->Get("ShowRegionFlags", &showRegions_);
	appearance_->Get("CheckUpdatesAtBoot", &updateAtBoot_);
	appearance_->Get("ShowBadges", &badges_);
	appearance_->Get("GridColumns", &columns_);
	appearance_->Get("GridRows", &rows_);
	std::string startPage;
	appearance_->Get("StartPage", &startPage);
	const auto startKey = std::find(std::begin(START_PAGE_KEYS), std::end(START_PAGE_KEYS), startPage);
	startPage_ = startKey != std::end(START_PAGE_KEYS) ? (int)(startKey - std::begin(START_PAGE_KEYS)) : 0;
	view_ = startPage_;
	columns_ = std::clamp(columns_, 2, 6);
	rows_ = std::clamp(rows_, 1, 4);
	for (auto &[key, value] : ini_.GetOrCreateSection("Favorites")->ToMap()) {
		if (value == "True") {
			favorites_.insert(key);
		}
	}
	for (int i = 0; i < 30; ++i) {
		std::string key;
		ini_.GetOrCreateSection("Recent")->Get(StringFromInt(i), &key);
		if (!key.empty()) {
			recentKeys_.push_back(std::move(key));
		}
	}
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
	window_ = SDL_CreateWindow("PPSSPP NX", WIDTH, HEIGHT, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL);
	if (!window_) {
		return false;
	}
	renderer_ = SDL_CreateRenderer(window_, "opengles2");
	if (!renderer_) {
		return false;
	}
	SDL_SetRenderLogicalPresentation(renderer_, WIDTH, HEIGHT, SDL_LOGICAL_PRESENTATION_LETTERBOX);
	SDL_SetRenderVSync(renderer_, 1);
	SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
	InitRoundTexture();
#if defined(__SWITCH2__)
	if (joyConMouseEnabled_) {
		joyConMouse_.Start(SDL_GetWindowID(window_));
	}
#endif
	plReady_ = R_SUCCEEDED(plInitialize(PlServiceType_User));
	if (!LoadFonts()) {
		return false;
	}
	LoadAtlasArt();
	int padCount = 0;
	SDL_JoystickID *ids = SDL_GetGamepads(&padCount);
	for (int i = 0; i < padCount; ++i) {
		pads_[ids[i]] = SDL_OpenGamepad(ids[i]);
	}
	SDL_free(ids);
	InitAudio();
	worker_ = std::thread(&Launcher::DecodeWorker, this);
	startedAt_ = SDL_GetTicks();
	SwitchLibrary::Start();
	LoadLibrary();
	Achievements::Initialize();
	packerGeneration_ = GamePacker::Generation();
	if (updateAtBoot_) {
		updateTask_ = std::make_unique<SwitchUpdateTask>();
		updateTask_->StartCheck();
	}
	return true;
}

// ppsspp.ini and controls.ini store every value, so a changed default doesn't reach them by itself.
void Launcher::UpdateDefaults() {
	int version = 0;
	appearance_->Get("DefaultsVersion", &version);
	if (version >= 1) {
		return;
	}
	g_Config.bGameBootAnimation = true;
	if (!KeyMap::InputMappingsFromPspButton(CTRL_HOME, nullptr, false)) {
		KeyMap::MultiInputMapping home(InputMapping(DEVICE_ID_PAD_0, NKCODE_BUTTON_10));
		home.mappings.push_back(InputMapping(DEVICE_ID_PAD_0, NKCODE_BUTTON_9));
		KeyMap::SetInputMapping(CTRL_HOME, home, false);
	}
	g_Config.Save("SwitchLauncher::UpdateDefaults");
	appearance_->Set("DefaultsVersion", 1);
}

bool Launcher::LoadFonts() {
	for (auto &[key, value] : text_) {
		SDL_DestroyTexture(value.texture);
	}
	text_.clear();
	textWidths_.clear();
	textBytes_ = 0;
	textEngine_.reset(new TextEngine());
	fontData_.clear();
	int outputWidth = WIDTH, outputHeight = HEIGHT;
	SDL_GetRenderOutputSize(renderer_, &outputWidth, &outputHeight);
	fontScale_ = std::max(1.f, outputHeight / (float)HEIGHT);
	PlSharedFontType preferred = PlSharedFontType_Standard;
	if (g_Config.sLanguageIni == "zh_CN") {
		preferred = PlSharedFontType_ChineseSimplified;
	} else if (g_Config.sLanguageIni == "zh_TW") {
		preferred = PlSharedFontType_ChineseTraditional;
	} else if (g_Config.sLanguageIni == "ko_KR") {
		preferred = PlSharedFontType_KO;
	}
	bool loaded = false;
	for (int index = -1; index < PlSharedFontType_Total; ++index) {
		const auto type = index < 0 ? preferred : (PlSharedFontType)index;
		if (index >= 0 && type == preferred) {
			continue;
		}
		PlFontData data{};
		if (plReady_ && R_SUCCEEDED(plGetSharedFontByType(&data, type))) {
			loaded |= textEngine_->AddFont(data.address, data.size);
		}
	}
	for (const char *name : {"NotoSans", "NotoSansArabic", "NotoSansHebrew", "NotoSansKhmer", "NotoSansLao", "NotoSansThai",
							 "NotoSansSymbols", "NotoSansSymbols2"}) {
		size_t size = 0;
		std::unique_ptr<uint8_t[]> data(g_VFS.ReadFile((std::string("launcher/fonts/") + name + "-Regular.ttf").c_str(), &size));
		if (data && size) {
			fontData_.emplace_back(data.get(), data.get() + size);
			loaded |= textEngine_->AddFont(fontData_.back().data(), fontData_.back().size());
		}
	}
	if (!loaded) {
		SDL_SetError("No usable launcher fonts");
	}
	return loaded;
}

void Launcher::SelectGraphicsBackend(int backend) {
	g_Config.iGPUBackend = backend;
	g_Config.Save("SwitchLauncher::GraphicsBackendSelected");
}

void Launcher::SaveAppearance() {
	for (const char *key : {"TextColor", "SecondaryTextColor", "SelectedTextColor", "AccentColor", "Sort", "Sounds", "Classic", "Columns", "Rows"}) {
		appearance_->Delete(key);
	}
	appearance_->Set("Theme", THEME_KEYS[(int)theme_]);
	appearance_->Set("Animations", animations_);
#if defined(__SWITCH2__)
	appearance_->Set("JoyConMouse", joyConMouseEnabled_);
#endif
	appearance_->Set("PlayGamePreview", playGamePreview_);
	appearance_->Set("ShowTitles", titles_);
	appearance_->Set("ShowRegionFlags", showRegions_);
	appearance_->Set("CheckUpdatesAtBoot", updateAtBoot_);
	appearance_->Set("ShowBadges", badges_);
	appearance_->Set("GridColumns", columns_);
	appearance_->Set("GridRows", rows_);
	appearance_->Set("StartPage", START_PAGE_KEYS[startPage_]);
	Section *favorites = ini_.GetOrCreateSection("Favorites");
	favorites->Clear();
	for (const std::string &key : favorites_) {
		favorites->Set(key, true);
	}
	Section *recent = ini_.GetOrCreateSection("Recent");
	recent->Clear();
	for (size_t i = 0; i < recentKeys_.size(); ++i) {
		recent->Set(StringFromInt((int)i), recentKeys_[i]);
	}
	Section *titles = ini_.GetOrCreateSection("Titles");
	for (const Entry &game : games_) {
		if (game.known) {
			titles->Set(game.key, KnownGame(game));
		}
	}
	if (!WriteLauncherConfig(ini_)) {
		ERROR_LOG(Log::System, "Could not save launcher settings");
	}
}

void Launcher::Save() {
	SaveAppearance();
	g_Config.Save("SwitchLauncher");
}

void Launcher::Fill(float x, float y, float w, float h, SDL_Color color) {
	SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
	SDL_FRect rect{x, y, w, h};
	SDL_RenderFillRect(renderer_, &rect);
}

void Launcher::InitRoundTexture() {
	// Large circles have their own, so their edges stay sharp.
	for (size_t i = 0; i < roundTextures_.size(); ++i) {
		const int size = ROUND_SIZES[i];
		const float center = (size - 1) * .5f, radius = size * .5f;
		std::vector<uint8_t> pixels((size_t)size * size * 4, 255);
		for (int y = 0; y < size; ++y) {
			for (int x = 0; x < size; ++x) {
				const float dx = x - center, dy = y - center;
				pixels[(y * size + x) * 4 + 3] = (uint8_t)(255 * std::clamp(radius - std::sqrt(dx * dx + dy * dy), 0.f, 1.f));
			}
		}
		SDL_Texture *texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, size, size);
		if (texture && !SDL_UpdateTexture(texture, nullptr, pixels.data(), size * 4)) {
			SDL_DestroyTexture(texture);
			texture = nullptr;
		}
		if (texture) {
			SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
			SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
		}
		roundTextures_[i] = texture;
	}
}

void Launcher::Round(float x, float y, float w, float h, float radius, SDL_Color color) {
	if (w <= 0 || h <= 0 || !color.a) {
		return;
	}
	radius = std::clamp(radius, 0.f, std::min(w, h) * .5f);
	SDL_Texture *texture = roundTextures_[radius > ROUND_SIZES[0] * .6f];
	if (!texture || radius < 1) {
		Fill(x, y, w, h, color);
		return;
	}
	const float xs[] = {x, x + radius, x + w - radius, x + w};
	const float ys[] = {y, y + radius, y + h - radius, y + h};
	constexpr float uv[] = {0, .5f, .5f, 1};
	const SDL_FColor tint{color.r / 255.f, color.g / 255.f, color.b / 255.f, color.a / 255.f};
	SDL_Vertex vertices[16];
	for (int row = 0; row < 4; ++row) {
		for (int column = 0; column < 4; ++column) {
			vertices[row * 4 + column] = {{xs[column], ys[row]}, tint, {uv[column], uv[row]}};
		}
	}
	static constexpr std::array<int, 54> indices = [] {
		std::array<int, 54> result{};
		int index = 0;
		for (int row = 0; row < 3; ++row) {
			for (int column = 0; column < 3; ++column) {
				const int a = row * 4 + column;
				for (int vertex : {a, a + 1, a + 5, a, a + 5, a + 4}) {
					result[index++] = vertex;
				}
			}
		}
		return result;
	}();
	SDL_RenderGeometry(renderer_, texture, vertices, 16, indices.data(), (int)indices.size());
}

void Launcher::Panel(float x, float y, float w, float h, bool selected) {
	const float radius = h <= 60 ? h / 2 : 22;
	if (selected) {
		Ring({x, y, w, h}, radius);
	}
	Round(x, y, w, h, radius, selected ? TILE_FOCUSED : TILE);
}

// Around what has the focus. What it surrounds is drawn over it.
void Launcher::Ring(SDL_FRect rect, float radius) { Round(rect.x - 4, rect.y - 4, rect.w + 8, rect.h + 8, radius + 4, INK); }

void Launcher::Symbol(const char *name, float x, float y, float size, SDL_Color color) {
	const int pixels = std::max(1, (int)std::lround(size * fontScale_));
	const std::string key = StringFromFormat("%s:%d", name, pixels);
	auto found = atlasArt_.find(key);
	if (found == atlasArt_.end()) {
		SDL_Texture *texture = nullptr;
		Image image;
		// The drawings are 48 units wide.
		if (RasterizeSVGImage("launcher/quick_menu.svg", name, pixels / 48.f, &image)) {
			for (int i = 0; i < image.width() * image.height(); ++i) {
				image.dat[i] |= 0x00FFFFFF;
			}
			texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, image.width(), image.height());
			if (texture) {
				SDL_UpdateTexture(texture, nullptr, image.data(), image.width() * 4);
				SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
			}
		} else {
			ERROR_LOG(Log::System, "Could not load the icon %s", name);
		}
		found = atlasArt_.emplace(key, texture).first;
	}
	if (!found->second) {
		return;
	}
	float width = 0, height = 0;
	SDL_GetTextureSize(found->second, &width, &height);
	width /= fontScale_;
	height /= fontScale_;
	SDL_SetTextureColorMod(found->second, color.r, color.g, color.b);
	SDL_SetTextureAlphaMod(found->second, color.a);
	const SDL_FRect destination{x - width / 2, y - height / 2, width, height};
	SDL_RenderTexture(renderer_, found->second, nullptr, &destination);
}

// An image with rounded corners, cut off to fill the box or fitted into it.
void Launcher::Picture(SDL_Texture *image, SDL_FRect rect, float radius, bool crop, bool bottomCorners) {
	float width = 0, height = 0;
	if (!SDL_GetTextureSize(image, &width, &height) || width <= 0 || height <= 0 || rect.w <= 0 || rect.h <= 0) {
		return;
	}
	const float ratio = (width / height) / (rect.w / rect.h);
	if (!crop && std::abs(ratio - 1) > .04f) {
		const float scale = std::min(rect.w / width, rect.h / height);
		rect = {rect.x + (rect.w - width * scale) * .5f, rect.y + (rect.h - height * scale) * .5f, width * scale, height * scale};
		radius = std::min(radius, 8.f);
	}
	const float uvWidth = crop || std::abs(ratio - 1) <= .04f ? std::min(1.f, 1 / ratio) : 1.f;
	const float uvHeight = crop || std::abs(ratio - 1) <= .04f ? std::min(1.f, ratio) : 1.f;
	constexpr int steps = 8;
	constexpr float fade = .5f;
	std::array<SDL_Vertex, (steps + 1) * 8 + 1> vertices;
	std::array<int, (steps + 1) * 4 * 9> indices;
	auto vertex = [&](float x, float y, float alpha) {
		SDL_Vertex result{{x, y}, {1, 1, 1, alpha}, {}};
		result.tex_coord.x = std::clamp((1 - uvWidth) / 2 + (x - rect.x) / rect.w * uvWidth, 0.f, 1.f);
		result.tex_coord.y = std::clamp((1 - uvHeight) / 2 + (y - rect.y) / rect.h * uvHeight, 0.f, 1.f);
		return result;
	};
	vertices[0] = vertex(rect.x + rect.w / 2, rect.y + rect.h / 2, 1);
	int count = 0;
	for (int corner = 0; corner < 4; ++corner) {
		const bool right = corner == 1 || corner == 2, bottom = corner >= 2;
		const float r = bottom && !bottomCorners ? 0 : std::min(radius, std::min(rect.w, rect.h) / 2);
		const float cx = right ? rect.x + rect.w - r : rect.x + r, cy = bottom ? rect.y + rect.h - r : rect.y + r;
		for (int step = 0; step <= steps; ++step) {
			const float angle = (float)(M_PI * (1 + corner * .5 + step * .5 / steps));
			const float nx = std::cos(angle), ny = std::sin(angle);
			vertices[1 + count * 2] = vertex(cx + nx * (r - fade), cy + ny * (r - fade), 1);
			vertices[2 + count * 2] = vertex(cx + nx * (r + fade), cy + ny * (r + fade), 0);
			++count;
		}
	}
	int index = 0;
	for (int i = 0; i < count; ++i) {
		const int a = 1 + i * 2, b = 1 + (i + 1) % count * 2;
		for (int v : {0, a, b, a, a + 1, b + 1, a, b + 1, b}) {
			indices[index++] = v;
		}
	}
	SDL_RenderGeometry(renderer_, image, vertices.data(), count * 2 + 1, indices.data(), index);
}

// One line of text, in the middle of the box's height. What doesn't fit is cut off, or scrolls past.
void Launcher::Line(SDL_FRect box, UiText rawvalue, int size, SDL_Color color, int align, bool scrolls, bool strong) {
	const std::string_view value = rawvalue;
	if (value.empty() || box.w <= 0) {
		return;
	}
	const float width = TextWidth(value, size), overflow = std::max(0.f, width - box.w);
	const float scroll = scrolls && animations_ ? overflow * (.5f + .5f * std::sin(SDL_GetTicks() / 1800.f - 1.5707963f)) : 0;
	const float x = overflow ? box.x - scroll : box.x + (box.w - width) * (align + 1) / 2;
	const float y = box.y + (box.h - size * 4 / 3.f) / 2;
	Clip clip(renderer_, box);
	Text(x, y, value, size, color);
	if (strong) {
		// The system font comes in one weight.
		Text(x + .6f, y, value, size, color);
	}
}

float Launcher::GlyphWidth(std::string_view button, float height) {
	return button.size() > 1 ? std::max(height, std::ceil(TextWidth(button, (int)(height * .58f)) + height * .6f)) : height;
}

// A button of the controller.
void Launcher::Glyph(std::string_view button, float x, float y, float height, SDL_Color face, SDL_Color ink) {
	const float width = GlyphWidth(button, height);
	Round(x, y, width, height, height / 2, face);
	Line({x, y - 1, width, height}, button, (int)(height * .58f), ink, 0, false, true);
}

// A button on a card, with the controller's button for it, to the left or right of edge. Returns where it is, for touch.
SDL_FRect Launcher::Action(float edge, float centerY, std::string_view button, UiText rawlabel, bool primary, int direction) {
	const std::string_view label = rawlabel;
	const float width = std::ceil(std::min(TextWidth(label, 19), 150.f)) + 1;
	const SDL_FRect rect{direction > 0 ? edge : edge - width - 72, centerY - 25, width + 72, 50};
	const SDL_Color ink = primary ? ON_INK : INK;
	Round(rect.x, rect.y, rect.w, rect.h, 25, primary ? INK : SDL_Color{41, 58, 86, 255});
	Glyph(button, rect.x + 18, centerY - 13, 26, ink, primary ? INK : ON_INK);
	Line({rect.x + 53, rect.y, width, rect.h}, label, 19, ink);
	return rect;
}

void Launcher::Tile(SDL_FRect rect, const char *icon, SDL_Color color, UiText rawlabel, UiText rawdetail, std::optional<bool> on, bool selected) {
	const std::string_view label = rawlabel, detail = rawdetail;
	Panel(rect.x, rect.y, rect.w, rect.h, selected);
	const SDL_FRect inner{rect.x + 22, rect.y + 22, rect.w - 44, rect.h - 44};
	Symbol(icon, inner.x + 17, inner.y + 18, 44, color);
	if (on) {
		Switch(inner.x + inner.w, inner.y + 17, 34, *on, true, TILE_SWITCH);
	}
	float bottom = inner.y + inner.h;
	if (!detail.empty()) {
		Line({inner.x, bottom - 24, inner.w, 24}, detail, 17, SOFT, -1, selected);
		bottom -= 26;
	}
	const auto lines = Wrap(label, inner.w, 22);
	const int count = std::min(detail.empty() ? 3 : 2, (int)lines.size());
	for (int i = 0; i < count; ++i) {
		Line({inner.x, bottom - (count - i) * 29, inner.w, 29}, lines[i], 22, INK, -1, false, true);
	}
}

float Launcher::PillWidth(UiText label) { return std::ceil(TextWidth(label, 18)) + 68; }

void Launcher::Pill(SDL_FRect rect, const char *icon, UiText label, SDL_Color color, bool selected) {
	Panel(rect.x, rect.y, rect.w, rect.h, selected);
	if (rect.w <= rect.h) {
		Symbol(icon, rect.x + rect.w / 2, rect.y + rect.h / 2, 28, color);
		return;
	}
	Symbol(icon, rect.x + 32, rect.y + rect.h / 2, 26, color);
	Line({rect.x + 50, rect.y, rect.w - 66, rect.h}, label, 18, color);
}

// A game with its picture, as the quick menu shows the current save state.
void Launcher::GameCard(Entry &entry, SDL_FRect rect, bool selected, bool launch) {
	constexpr float radius = 22;
	if (selected) {
		Ring(rect, radius);
	}
	Round(rect.x, rect.y, rect.w, rect.h, radius, selected ? TILE_FOCUSED : TILE);
	const float strip = std::clamp(rect.h - rect.w * .5556f, 102.f, 136.f);
	const SDL_FRect picture{rect.x, rect.y, rect.w, rect.h - strip};
	SDL_Texture *background = Artwork(entry, ".background");
	if (!background) {
		background = Artwork(entry, ".icon");
	}
	if (background) {
		SDL_SetTextureAlphaMod(background, 255);
		Picture(background, picture, radius, true, false);
	} else {
		Line(picture, entry.ps1 ? "PS1" : "PSP", 40, SOFT, 0);
	}
	if (entry.coverArt) {
		const SDL_FRect cover{picture.x + picture.w - (picture.h - 40) * 2 / 3 - 20, picture.y + 20, (picture.h - 40) * 2 / 3, picture.h - 40};
		if (SDL_Texture *texture = Artwork(entry)) {
			Round(cover.x - 3, cover.y - 1, cover.w + 6, cover.h + 8, 16, {0, 0, 0, 90});
			SDL_SetTextureAlphaMod(texture, 255);
			Picture(texture, cover, 12, true, true);
		}
	}
	if (showRegions_ && entry.region != GameRegion::VSH) {
		Flag(entry.region, picture.x + 18, picture.y + 18);
	}

	const float middle = rect.y + rect.h - strip / 2;
	float right = rect.x + rect.w - 24;
	if (launch) {
		launchRect_ = Action(right + 2, middle, "A", "Launch", selected);
		right = launchRect_.x - 12;
	}
	const float x = rect.x + 24, width = right - x;
	Line({x, middle - 41, width, 24}, entry.vsh ? "PSP XMB" : entry.ps1 ? "PS1" : "PSP", 17, SOFT);
	Line({x, middle - 17, width, 33}, entry.title, 25, INK, -1, true, true);
	Line({x, middle + 16, width, 24}, entry.id, 17, SOFT);
}

void Launcher::Switch(float right, float centerY, float height, bool on, bool enabled, SDL_Color color) {
	const float width = std::round(height * 56 / 30), x = right - width, y = centerY - height / 2;
	SDL_Color track = on ? color : SWITCH_OFF, knob{255, 255, 255, 255};
	if (!enabled) {
		track.a = knob.a = 100;
	}
	Round(x, y, width, height, height / 2, track);
	const float size = height - 8;
	Round(on ? right - 4 - size : x + 4, y + 4, size, size, size / 2, knob);
}

void Launcher::PageHeader(UiText rawtitle, UiText rawdetail, UiText rawcontext) {
	const std::string_view title = rawtitle, detail = rawdetail, context = rawcontext;
	Round(MARGIN, HEADER_TOP, 52, 52, 26, TILE);
	Symbol("I_QM_BACK", MARGIN + 25, HEADER_TOP + 26, 30, INK);
	const float contextWidth = context.empty() ? 0 : std::min(WIDTH / 3.f, TextWidth(context, 20)) + 24;
	const float x = MARGIN + 70, room = WIDTH - MARGIN - contextWidth - x;
	const float width = std::min(TextWidth(title, 32) + 2, detail.empty() ? room : room * .7f);
	Line({x, HEADER_TOP, width, 52}, title, 32, INK, -1, true, true);
	Line({x + width + 16, HEADER_TOP + 5, room - width - 16, 47}, detail, 20, SOFT, -1, true);
	Line({WIDTH - MARGIN - contextWidth, HEADER_TOP, contextWidth, 52}, context, 20, SOFT, 1, true);
}

void Launcher::ImageFit(SDL_Texture *image, SDL_FRect rect, bool crop) {
	float width = 0, height = 0;
	if (!SDL_GetTextureSize(image, &width, &height) || width <= 0 || height <= 0) {
		return;
	}
	const float scale = crop ? std::max(rect.w / width, rect.h / height) : std::min(rect.w / width, rect.h / height);
	SDL_FRect destination{rect.x + (rect.w - width * scale) * .5f, rect.y + (rect.h - height * scale) * .5f, width * scale, height * scale};
	SDL_Rect clip{(int)rect.x, (int)rect.y, (int)rect.w, (int)rect.h};
	SDL_SetRenderClipRect(renderer_, &clip);
	SDL_RenderTexture(renderer_, image, nullptr, &destination);
	SDL_SetRenderClipRect(renderer_, nullptr);
}

void Launcher::Flag(GameRegion region, float x, float y) {
	Fill(x, y, 36, 24, {245, 245, 245, 255});
	if (region == GameRegion::JAPAN) {
		for (int row = -7; row <= 7; ++row) {
			const float half = std::sqrt(49.f - row * row);
			Fill(x + 18 - half, y + 12 + row, half * 2, 1, {191, 32, 55, 255});
		}
	} else if (region == GameRegion::USA) {
		for (int stripe = 0; stripe < 13; stripe += 2) {
			Fill(x, y + stripe * 24.f / 13, 36, 24.f / 13, {178, 34, 52, 255});
		}
		Fill(x, y, 16, 13, {45, 55, 110, 255});
		for (int row = 0; row < 3; ++row) {
			for (int col = 0; col < 4; ++col) {
				Fill(x + 2 + col * 4, y + 2 + row * 4, 1, 1, {255, 255, 255, 255});
			}
		}
	} else if (region == GameRegion::EUROPE) {
		Fill(x, y, 36, 24, {20, 55, 149, 255});
		for (int i = 0; i < 12; ++i) {
			Fill(x + 17 + std::cos(i * 6.2831853f / 12) * 8, y + 11 + std::sin(i * 6.2831853f / 12) * 8, 2, 2, {255, 213, 48, 255});
		}
	} else {
		Fill(x, y, 36, 24, {45, 55, 75, 255});
		const char *code = region == GameRegion::KOREA		? "KR"
						   : region == GameRegion::HONGKONG ? "HK"
						   : region == GameRegion::ASIA		? "AS"
															: "--";
		Text(x + 5, y + 2, code, 17);
	}
}

std::vector<std::string> Launcher::Wrap(UiText rawtext, float width, int size) {
	const std::string_view text = rawtext;
	class Wrapper : public WordWrapper {
	public:
		Wrapper(std::string_view text, float width, std::function<float(std::string_view)> measure)
			: WordWrapper(text, width, FLAG_WRAP_TEXT), measure_(std::move(measure)) {}
		float MeasureWidth(std::string_view text) override { return measure_(text); }

	private:
		std::function<float(std::string_view)> measure_;
	};
	Wrapper wrapper(text, width, [&](std::string_view line) { return TextWidth(line, size); });
	std::vector<std::string> lines;
	SplitString(wrapper.Wrapped(), '\n', lines);
	return lines;
}

void Launcher::Wrapped(float x, float y, float width, std::string_view text, int size, int maxLines, SDL_Color color) {
	const auto lines = Wrap(text, width, size);
	for (int i = 0; i < std::min(maxLines, (int)lines.size()); ++i) {
		Text(x, y + i * (size + 7), lines[i] + (i + 1 == maxLines && i + 1 < (int)lines.size() ? "..." : ""), size, color);
	}
}

void Launcher::Cards(UiText title, const std::function<std::vector<Card>()> &build) {
	const Restore rail(rail_, nullptr);
	int selection = rowSelections_[std::string((std::string_view)title)], top = 0;
	constexpr int visible = 5, rowHeight = 106;
	constexpr float listWidth = 690, detailX = 778, detailWidth = WIDTH - MARGIN - detailX;
	std::vector<Card> cards;
	uint64_t refreshAt = 0;
	float touchStart = 0;
	int touchSelection = 0;
	bool moved = false;
	stickNavigation_.Reset();
	repeatDirection_ = 0;
	const Restore backdrop(backdrop_, std::function<void()>([&] {
		Background(PAGE_DIM);
		PageHeader(title, "Library & storage", cards.empty() ? std::string() : StringFromFormat("%d / %zu", selection + 1, cards.size()));
		if (cards.empty()) {
			return;
		}
		auto picture = [&](Card &card, SDL_FRect rect, SDL_Color color) {
			SDL_Texture *image = card.image.empty() ? card.icon.info ? Artwork(card.icon) : nullptr : RemoteImage(card.image);
			if (image) {
				SDL_SetTextureAlphaMod(image, 255);
				Picture(image, rect, 10, false, true);
			} else {
				Symbol("I_QM_SAVE", rect.x + rect.w / 2, rect.y + rect.h / 2, std::min(60.f, rect.h * .6f), color);
			}
		};
		for (int i = top; i < std::min((int)cards.size(), top + visible); ++i) {
			Card &card = cards[i];
			const SDL_FRect row{MARGIN, TOP + (i - top) * (float)rowHeight, listWidth, rowHeight - 10.f};
			const bool selected = i == selection;
			Round(row.x, row.y, row.w, row.h, 18, selected ? INK : TILE);
			picture(card, {row.x + 14, row.y + 13, 126, 70}, selected ? ON_INK : SOFT);
			const float x = row.x + 158, width = row.w - 158 - 18;
			Line({x, row.y + 14, width, 36}, card.title, 23, selected ? ON_INK : INK, -1, selected);
			Line({x, row.y + 50, width, 30}, card.subtitle, 18, selected ? ON_INK : SOFT, -1, selected);
		}
		Card &current = cards[selection];
		Panel(detailX, TOP, detailWidth, PANEL_HEIGHT);
		picture(current, {detailX + 20, TOP + 20, detailWidth - 40, 210}, SOFT);
		Wrapped(detailX + 22, TOP + 252, detailWidth - 44, current.title, 24, 2, INK);
		Wrapped(detailX + 22, TOP + 320, detailWidth - 44, current.metadata, 18, 2, SOFT);
		Wrapped(detailX + 22, TOP + 380, detailWidth - 44, current.description, 19, 5, INK);
		if ((int)cards.size() > visible) {
			const float height = visible * rowHeight - 10.f, thumb = std::max(24.f, height * visible / cards.size());
			Round(MARGIN + listWidth + 10, TOP + (height - thumb) * top / std::max(1, (int)cards.size() - visible), 4, thumb, 2, ACCENT);
		}
	}));
	while (Frame()) {
		if (SDL_GetTicks() >= refreshAt) {
			cards = build();
			refreshAt = SDL_GetTicks() + 500;
		}
		if (cards.empty()) {
			Message(title, "No entries available.");
			return;
		}
		selection = std::clamp(selection, 0, (int)cards.size() - 1);
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				rowSelections_[std::string((std::string_view)title)] = selection;
				stickNavigation_.Reset();
				repeatDirection_ = 0;
				return;
			}
			const int direction = Navigate(event);
			if (std::abs(direction) == 2) {
				selection = std::clamp(selection + (direction > 0 ? 1 : -1), 0, (int)cards.size() - 1);
			}
			if (event.type == SDL_EVENT_MOUSE_WHEEL) {
				selection = std::clamp(selection - (int)event.wheel.y, 0, (int)cards.size() - 1);
			}
			if (event.type == SDL_EVENT_FINGER_DOWN) {
				touchStart = event.tfinger.y;
				touchSelection = selection;
				moved = false;
			}
			if (event.type == SDL_EVENT_FINGER_MOTION && std::abs(event.tfinger.y - touchStart) > 16) {
				moved = true;
				selection =
					std::clamp(touchSelection - (int)std::round((event.tfinger.y - touchStart) / rowHeight), 0, (int)cards.size() - 1);
			}
			bool activate = Confirm(event);
			if (event.type == SDL_EVENT_MOUSE_BUTTON_UP || (event.type == SDL_EVENT_FINGER_UP && !moved)) {
				const float x = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x;
				const float y = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y;
				if (y < TOP - 8 || y >= FOOTER_TOP) {
					return;
				}
				if (x >= MARGIN && x <= MARGIN + listWidth && y >= TOP && y < TOP + visible * rowHeight) {
					const int hit = top + (int)((y - TOP) / rowHeight);
					if (hit < (int)cards.size()) {
						activate = hit == selection;
						selection = hit;
					}
				}
			}
			if (activate && cards[selection].open) {
				auto open = cards[selection].open;
				open();
				refreshAt = 0;
				stickNavigation_.Reset();
				repeatDirection_ = 0;
				break;
			}
		}
		top = std::clamp(top, std::max(0, selection - visible + 1), selection);
		backdrop_();
		Footer("A  Open        B  Back");
		Present();
	}
}

// The page behind a popup, darkened. Returns the popup's box, in the middle of the screen.
SDL_FRect Launcher::Popup(float width, float height) {
	if (backdrop_) {
		backdrop_();
	} else {
		Background(PAGE_DIM);
	}
	Fill(0, 0, WIDTH, HEIGHT, {0, 0, 0, 130});
	const SDL_FRect box{std::round((WIDTH - width) / 2), std::round((HEIGHT - height) / 2), width, height};
	Round(box.x - 6, box.y - 2, box.w + 12, box.h + 18, 26, {0, 0, 0, 60});
	Round(box.x, box.y, box.w, box.h, 22, POPUP);
	return box;
}

void Launcher::Message(UiText rawtitle, UiText rawtext) {
	const std::string title((std::string_view)rawtitle);
	const std::string text((std::string_view)rawtext);
	constexpr float width = 800, inset = 28, lineHeight = 30;
	const auto lines = Wrap(text, width - inset * 2, 20);
	const int visible = std::min(12, (int)lines.size());
	int top = 0;
	float touchStart = 0;
	int touchTop = 0;
	bool dragged = false;
	repeatDirection_ = 0;
	while (Frame()) {
		const int last = std::max(0, (int)lines.size() - visible);
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event) || Confirm(event)) {
				repeatDirection_ = 0;
				return;
			}
			const int direction = Navigate(event);
			if (direction) {
				top = std::clamp(top + (direction > 0 ? 1 : -1), 0, last);
			}
			if (event.type == SDL_EVENT_FINGER_DOWN) {
				touchStart = event.tfinger.y;
				touchTop = top;
				dragged = false;
			}
			if (event.type == SDL_EVENT_FINGER_MOTION && std::abs(event.tfinger.y - touchStart) > 16) {
				dragged = true;
				top = std::clamp(touchTop - (int)std::round((event.tfinger.y - touchStart) / lineHeight), 0, last);
			}
			if (event.type == SDL_EVENT_MOUSE_BUTTON_UP || (event.type == SDL_EVENT_FINGER_UP && !dragged)) {
				return;
			}
		}
		const SDL_FRect box = Popup(width, 92 + visible * lineHeight + 20);
		Line({box.x + inset, box.y + 22, box.w - inset * 2, 40}, title, 25, INK, -1, true, true);
		for (int i = top; i < top + visible; ++i) {
			Text(box.x + inset, box.y + 80 + (i - top) * lineHeight, lines[i], 20, SOFT);
		}
		if (last) {
			const float track = visible * lineHeight, thumb = std::max(24.f, track * visible / lines.size());
			Round(box.x + box.w - 14, box.y + 80 + (track - thumb) * top / last, 4, thumb, 2, ACCENT);
		}
		Footer("A / B  Back");
		Present();
	}
}

void Launcher::Gradient(SDL_FRect rect, SDL_Color top, SDL_Color bottom) {
	SDL_FColor a{top.r / 255.f, top.g / 255.f, top.b / 255.f, top.a / 255.f};
	SDL_FColor b{bottom.r / 255.f, bottom.g / 255.f, bottom.b / 255.f, bottom.a / 255.f};
	SDL_Vertex vertices[] = {{{rect.x, rect.y}, a, {}},
							 {{rect.x + rect.w, rect.y}, a, {}},
							 {{rect.x + rect.w, rect.y + rect.h}, b, {}},
							 {{rect.x, rect.y + rect.h}, b, {}}};
	const int indices[] = {0, 1, 2, 0, 2, 3};
	SDL_RenderGeometry(renderer_, nullptr, vertices, 4, indices, 6);
}

float Launcher::TextWidth(UiText rawvalue, int size) {
	const std::string_view value = rawvalue;
	const std::string key = StringFromInt(size) + ":" + std::string(value);
	auto found = textWidths_.find(key);
	if (found != textWidths_.end()) {
		return found->second;
	}
	const float width = textEngine_->Measure(value, (int)std::lround(size * fontScale_)) / fontScale_;
	if (textWidths_.size() > 2048) {
		textWidths_.clear();
	}
	textWidths_.emplace(key, width);
	return width;
}

void Launcher::Text(float x, float y, UiText rawvalue, int size, SDL_Color color) {
	const std::string_view value = rawvalue;
	if (value.empty()) {
		return;
	}
	if (!color.a) {
		color = INK;
	}
	const std::string key = StringFromInt(size) + ":" + std::string(value);
	auto it = text_.find(key);
	if (it == text_.end()) {
		const auto bitmap = textEngine_->Render(value, (int)std::lround(size * fontScale_));
		const size_t budget = TextBudget(fontScale_);
		while (!text_.empty() && (textBytes_ + bitmap.rgba.size() > budget || text_.size() >= 512)) {
			auto victim =
				std::min_element(text_.begin(), text_.end(), [](const auto &a, const auto &b) { return a.second.use < b.second.use; });
			textBytes_ -= victim->second.bytes;
			SDL_DestroyTexture(victim->second.texture);
			text_.erase(victim);
		}
		SDL_Texture *texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, bitmap.width, bitmap.height);
		if (!texture) {
			return;
		}
		SDL_UpdateTexture(texture, nullptr, bitmap.rgba.data(), bitmap.width * 4);
		SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
		it = text_.emplace(key, Texture{texture, ++use_, bitmap.rgba.size()}).first;
		textBytes_ += bitmap.rgba.size();
	}
	it->second.use = ++use_;
	SDL_SetTextureColorMod(it->second.texture, color.r, color.g, color.b);
	SDL_SetTextureAlphaMod(it->second.texture, color.a);
	float w = 0, h = 0;
	SDL_GetTextureSize(it->second.texture, &w, &h);
	SDL_FRect destination{x, y, w / fontScale_, h / fontScale_};
	SDL_RenderTexture(renderer_, it->second.texture, nullptr, &destination);
}

void Launcher::Icon(int kind, float x, float y, float size, SDL_Color color) {
	SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
	const int points = kind == 2 ? 10 : 48;
	for (int i = 0; i < points; ++i) {
		auto point = [&](int j) {
			float radius = size / 2 * (kind == 2 && j % 2 ? 0.45f : 1.f);
			float angle = j * 6.2831853f / points - 1.5707963f;
			return SDL_FPoint{x + std::cos(angle) * radius, y + std::sin(angle) * radius};
		};
		SDL_FPoint a = point(i), b = point(i + 1);
		if (kind == 2) {
			const SDL_FColor fill{color.r / 255.f, color.g / 255.f, color.b / 255.f, color.a / 255.f};
			const SDL_Vertex vertices[] = {{{x, y}, fill, {0, 0}}, {a, fill, {0, 0}}, {b, fill, {0, 0}}};
			SDL_RenderGeometry(renderer_, nullptr, vertices, 3, nullptr, 0);
		} else {
			SDL_RenderLine(renderer_, a.x, a.y, b.x, b.y);
		}
	}
}

void Launcher::Background(uint8_t dim) {
	constexpr SDL_Color blue{36, 77, 117, 255};
	Fill(0, 0, WIDTH, HEIGHT, theme_ == Theme::CLASSIC ? SDL_Color{8, 12, 24, 255} : blue);
	if (theme_ == Theme::CLASSIC) {
		SDL_Texture *background = visible_.empty() ? nullptr : Artwork(games_[visible_[selection_]], ".background");
		if (background) {
			SDL_SetTextureAlphaMod(background, 120);
			SDL_FRect destination{0, 0, WIDTH, HEIGHT};
			ImageFit(background, destination, true);
			Gradient(destination, {8, 12, 24, 45}, {8, 12, 24, 245});
		}
	} else if (theme_ == Theme::WAVES) {
		if (SDL_Texture *shade = atlasArt_["I_BG"]) {
			SDL_SetTextureColorMod(shade, blue.r, blue.g, blue.b);
			SDL_RenderTexture(renderer_, shade, nullptr, nullptr);
		}
		Waves();
	} else {
		const float t = animations_ ? SDL_GetTicks() / 1000.f : 0;
		for (int i = 0; i < WIDTH * HEIGHT / (120 * 120); ++i) {
			const float x = (i * 467 % WIDTH);
			const float y = (i * 239 % HEIGHT) + 40.f * std::cos(i * 7.2f + t * 1.3f);
			const float s = 22.f, angle = std::sin(i + t), c = std::cos(angle), sn = std::sin(angle);
			auto point = [&](float px, float py) { return SDL_FPoint{x + px * c - py * sn, y + px * sn + py * c}; };
			SDL_SetRenderDrawColor(renderer_, 255, 255, 255, 19);
			if (i % 4 == 0) {
				SDL_FPoint a = point(-s, -s), b = point(s, s), d = point(-s, s), e = point(s, -s);
				SDL_RenderLine(renderer_, a.x, a.y, b.x, b.y);
				SDL_RenderLine(renderer_, d.x, d.y, e.x, e.y);
			} else if (i % 4 == 1) {
				Icon(4, x, y, s * 2, {255, 255, 255, 19});
			} else if (i % 4 == 2) {
				SDL_FPoint points[] = {point(-s, -s), point(s, -s), point(s, s), point(-s, s), point(-s, -s)};
				SDL_RenderLines(renderer_, points, 5);
			} else {
				SDL_FPoint points[] = {point(0, -s), point(s, s), point(-s, s), point(0, -s)};
				SDL_RenderLines(renderer_, points, 4);
			}
		}
	}
	Fill(0, 0, WIDTH, HEIGHT, {6, 11, 21, dim});
}

// The same two waves as WaveAnimation in UI/Background.cpp.
void Launcher::Waves() {
	constexpr int steps = 160, rows = 3;
	constexpr SDL_FColor crest{1, 1, 1, .2f}, clear{1, 1, 1, 0};
	const double t = animations_ ? SDL_GetTicks() / 1000.0 : 0;
	for (int wave = 0; wave < 2; ++wave) {
		std::array<SDL_Vertex, (steps + 1) * rows> vertices;
		std::array<int, steps * (rows - 1) * 6> indices;
		for (int i = 0; i <= steps; ++i) {
			const double x = (double)i * WIDTH / steps;
			const double height = wave ? sin(x * .0044 + t * .4) * .07 + sin(x * .003 + t * .1) * .02 + sin(x * .001 + t * .3) * .01
									   : sin(x * .005 + t * .8) * .05 + sin(x * .002 + t * .25) * .02 + sin(x * .001 + t * .3) * .03;
			const float y = (float)(height + .625) * HEIGHT;
			// A short fade above the crest smooths its edge.
			vertices[i * rows] = {{(float)x, y - 3}, clear, {}};
			vertices[i * rows + 1] = {{(float)x, y}, crest, {}};
			vertices[i * rows + 2] = {{(float)x, HEIGHT}, clear, {}};
		}
		int index = 0;
		for (int i = 0; i < steps; ++i) {
			for (int row = 0; row < rows - 1; ++row) {
				const int a = i * rows + row;
				for (int vertex : {a, a + rows, a + rows + 1, a, a + rows + 1, a + 1}) {
					indices[index++] = vertex;
				}
			}
		}
		SDL_RenderGeometry(renderer_, nullptr, vertices.data(), (int)vertices.size(), indices.data(), (int)indices.size());
	}
}

void Launcher::Footer(UiText rawvalue) {
	std::string_view value = rawvalue;
	std::string libraryHints;
	if (value.empty()) {
#if defined(__SWITCH2__)
		for (const auto &hint :
			 {std::pair{"A", "Launch"}, {"Y", "Game menu"}, {"-", "GameShare"}, {"+", "Settings"}, {"B", "Quit"}}) {
#else
		for (const auto &hint : {std::pair{"A", "Launch"}, {"Y", "Game menu"}, {"+", "Settings"}, {"B", "Quit"}}) {
#endif
			if (!libraryHints.empty()) {
				libraryHints += "        ";
			}
			libraryHints += std::string(hint.first) + "  " + std::string(Tr(hint.second));
		}
		value = libraryHints;
	}
	constexpr float glyph = 26, gap = 26, logoWidth = 110;
	struct Hint {
		std::string_view button, action;
		float width;
	};
	std::vector<std::vector<Hint>> lines(1);
	float rowWidth = 0;
	while (!value.empty()) {
		const size_t next = value.find("        ");
		const auto hint = value.substr(0, next);
		const size_t split = hint.find("  ");
		// Short keys are the name on the button itself.
		const auto key = hint.substr(0, split);
		const auto button = key.size() > 5 ? Tr(key) : key;
		const auto action = split == std::string_view::npos ? std::string_view{} : Tr(hint.substr(split + 2));
		const float width = action.empty() ? TextWidth(button, 18) : GlyphWidth(button, glyph) + 10 + TextWidth(action, 18);
		if (rowWidth && rowWidth + width + gap > WIDTH - MARGIN * 2 - logoWidth) {
			lines.emplace_back();
			rowWidth = 0;
		}
		lines.back().push_back({button, action, width});
		rowWidth += width + gap;
		if (next == std::string_view::npos) {
			break;
		}
		value.remove_prefix(next + 8);
	}
	for (size_t line = 0; line < lines.size(); ++line) {
		float x = WIDTH - MARGIN + gap;
		for (const auto &hint : lines[line]) {
			x -= hint.width + gap;
		}
		const float y = FOOTER_TOP + 4 - (lines.size() - 1) * 15.f + line * 30.f;
		for (const auto &hint : lines[line]) {
			if (hint.action.empty()) {
				// Not about a button.
				Line({x, y - 1, hint.width + 2, glyph}, hint.button, 18, SOFT);
			} else {
				Glyph(hint.button, x, y, glyph, INK, ON_INK);
				const float width = GlyphWidth(hint.button, glyph) + 10;
				Line({x + width, y - 1, hint.width - width + 2, glyph}, hint.action, 18, SOFT);
			}
			x += hint.width + gap;
		}
	}
	const auto logo = atlasArt_.find("I_LOGO");
	if (logo != atlasArt_.end() && logo->second) {
		SDL_SetTextureColorMod(logo->second, INK.r, INK.g, INK.b);
		float width = 0, height = 1;
		SDL_GetTextureSize(logo->second, &width, &height);
		const SDL_FRect rect{MARGIN, FOOTER_TOP + 6, 21 * width / height, 21};
		SDL_RenderTexture(renderer_, logo->second, nullptr, &rect);
	}
}

void Launcher::Present(const Path &previewGame) {
	UpdateGamePreview(previewGame);
	if (animations_) {
		const float alpha = std::max(0.f, 1.f - (SDL_GetTicks() - startedAt_) / 180.f);
		if (alpha > 0) {
			Fill(0, 0, WIDTH, HEIGHT, {0, 0, 0, (uint8_t)(alpha * 255)});
		}
	}
#if defined(__SWITCH2__)
	joyConMouse_.Draw(renderer_);
#endif
	if (!SDL_RenderPresent(renderer_)) {
		if (!presentFailureLogged_) {
			const std::string error = StringFromFormat("SDL frame presentation failed: %s", SDL_GetError());
			ERROR_LOG(Log::System, "%s", error.c_str());
			presentFailureLogged_ = true;
		}
		return;
	}
	int width = WIDTH, height = HEIGHT;
	SDL_GetWindowSizeInPixels(window_, &width, &height);
	saltynx_set_resolution(width, height);
	saltynx_frame(2);
	// Every second frame is enough while only the background moves.
	if (SDL_GetTicks() - inputAt_ > 1500 && pendingArt_.empty()) {
		SDL_WaitEventTimeout(nullptr, 18);
	} else {
		SDL_Delay(1);
	}
}

// Docked or undocked. SDL keeps the size that the screen had at its start: another one is a display mode.
void Launcher::FollowScreen() {
	const SDL_DisplayID display = SDL_GetDisplayForWindow(window_);
	const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode(display);
	SDL_DisplayMode mode{};
	const bool initial = desktop && desktop->w == screen_.x && desktop->h == screen_.y;
	if (initial || SDL_GetClosestFullscreenDisplayMode(display, screen_.x, screen_.y, 0, false, &mode)) {
		SDL_SetWindowFullscreenMode(window_, initial ? nullptr : &mode);
	}
	SDL_SetRenderLogicalPresentation(renderer_, WIDTH, HEIGHT, SDL_LOGICAL_PRESENTATION_LETTERBOX);
	LoadFonts();
}

bool Launcher::Frame() {
	Achievements::Idle();
	g_DownloadManager.Update();
	g_GameManager.Update();
	GamePacker::UpdateOnUIThread();
	if (packerGeneration_ != GamePacker::Generation()) {
		packerGeneration_ = GamePacker::Generation();
		const auto result = GamePacker::LastResult();
		if (result.success && result.oldPath != result.newPath) {
			MoveLibraryState(result.oldPath, result.newPath);
		}
		SwitchLibrary::RequestScan();
	}
	running_ = running_ && appletMainLoop();
	const SDL_Point screen = ScreenSize();
	if (screen.x != screen_.x || screen.y != screen_.y) {
		screen_ = screen;
		FollowScreen();
	}
	PumpArtwork();
	if (SDL_GetTicks() >= metadataAt_) {
		metadataAt_ = SDL_GetTicks() + 500;
		RefreshMetadata();
	}
	const SwitchUpdateState update = updateTask_ ? updateTask_->State() : SwitchUpdateState::UpToDate;
	updateAvailable_ = update == SwitchUpdateState::UpdateAvailable;
	// In the middle of these the console does not go to sleep, which would cut off the network and USB drives.
	const bool working =
		busy_ || update == SwitchUpdateState::Downloading || g_GameManager.GetState() != GameManagerState::IDLE || GamePacker::IsBusy();
	if (working != awake_) {
		awake_ = working;
		appletSetMediaPlaybackState(awake_);
	}
	return running_ && result_.action == Action::Unavailable;
}

static bool OnExternalStorage(const Path &path) {
	const std::string &text = path.ToString();
	return text.find(':') != std::string::npos && !startsWith(text, "sdmc:");
}

// Whether a game's title and icon could be read. Not when its drive or share was gone: those come back.
static bool WasRead(GameInfo &info) {
	std::lock_guard<std::mutex> guard(info.lock);
	return !info.id.empty() && (!(info.hasFlags & GameInfoFlags::ICON) || !info.icon.data.empty());
}

void Launcher::LoadLibrary() {
	xmbPath_ = GetVSHBootPath();
	auto paths = SwitchLibrary::GetGames();
	if (!xmbPath_.empty()) {
		paths.push_back(xmbPath_);
	}
	for (const std::string &recent : g_recentFiles.GetRecentFiles()) {
		if (!recent.empty()) {
			const Path recentPath(recent);
			if (equalsNoCase(recentPath.GetFilename(), "vshmain.prx") && !File::Exists(recentPath)) {
				continue;
			}
			paths.push_back(recentPath);
		}
	}
	std::set<std::string> coverFiles;
	for (const auto &file : FolderEntries(Path(ART_DIRECTORY))) {
		coverFiles.insert(file.name);
	}
	RetryArtwork();
	std::unordered_map<std::string, size_t> identities;
	libraryGeneration_ = SwitchLibrary::Generation();
	std::string previous = !visible_.empty() && selection_ < (int)visible_.size() ? games_[visible_[selection_]].key : "";
	const auto known = ini_.GetOrCreateSection("Titles")->ToMap();
	games_.clear();
	visible_.clear();
	for (const Path &path : paths) {
		const std::string identity = StableGameIdentity(path);
		const auto [found, inserted] = identities.emplace(identity, games_.size());
		if (!inserted) {
			Entry &primary = games_[found->second];
			const std::string oldKey = ArtKey(path);
			if (oldKey != primary.key) {
				if (previous == oldKey) {
					previous = primary.key;
				}
				if (favorites_.count(oldKey)) {
					favorites_.insert(primary.key);
				}
				std::replace(recentKeys_.begin(), recentKeys_.end(), oldKey, primary.key);
				std::string alias;
				Section *aliases = ini_.GetOrCreateSection("Aliases");
				if (!aliases->Get(primary.key, &alias) && aliases->Get(oldKey, &alias)) {
					aliases->Set(primary.key, alias);
					primary.title = alias;
				}
				for (const char *suffix : {".cover.png", ".background.png"}) {
					const Path source(std::string(ART_DIRECTORY) + "/" + oldKey + suffix);
					const Path target(std::string(ART_DIRECTORY) + "/" + primary.key + suffix);
					if (File::Exists(source) && !File::Exists(target)) {
						File::Copy(source, target);
						if (std::string_view(suffix) == ".cover.png") {
							primary.coverArt = File::Exists(target);
						}
					}
				}
			}
			continue;
		}
		Entry game;
		game.path = path;
		game.identity = identity;
		game.key = ArtKey(path);
		const std::string vshTitle = GetVSHTitle(path);
		game.title = vshTitle.empty() ? path.GetFilename() : vshTitle;
		game.vsh = !vshTitle.empty();
		game.coverArt = coverFiles.count(game.key + ".cover.png") != 0;
		if (const auto it = known.find(game.key); it != known.end()) {
			ReadKnownGame(it->second, &game);
		}
		GameInfoFlags ready = GameInfoFlags::EMPTY;
		game.info = g_gameInfoCache->TryGetInfo(path, GameInfoFlags::PARAM_SFO, &ready, TaskPriority::LOW);
		if (game.info && (ready & GameInfoFlags::PARAM_SFO) && OnExternalStorage(path) && !WasRead(*game.info)) {
			g_gameInfoCache->Forget(path);
			game.info = g_gameInfoCache->TryGetInfo(path, GameInfoFlags::PARAM_SFO, nullptr, TaskPriority::LOW);
		}
		ini_.GetOrCreateSection("Aliases")->Get(game.key, &game.title);
		games_.push_back(std::move(game));
	}
	std::set<std::string> recent;
	recentKeys_.erase(std::remove_if(recentKeys_.begin(), recentKeys_.end(), [&](const auto &key) { return !recent.insert(key).second; }),
					  recentKeys_.end());
	// Without a selection yet, the library opens on the game played last: the first of the Recent tab.
	const auto recentPaths = g_recentFiles.GetRecentFiles();
	if (previous.empty() && !recentKeys_.empty()) {
		previous = recentKeys_.front();
	} else if (previous.empty() && !recentPaths.empty()) {
		const std::string identity = StableGameIdentity(Path(recentPaths.front()));
		for (const Entry &game : games_) {
			if (game.identity == identity) {
				previous = game.key;
				break;
			}
		}
	}
	RefreshMetadata();
	FilterLibrary();
	for (size_t i = 0; i < visible_.size(); ++i) {
		if (games_[visible_[i]].key == previous) {
			selection_ = (int)i;
			break;
		}
	}
}

bool Launcher::EnsureGameInfo(Entry &entry, bool requireID) {
	entry.info = InfoNow(entry.path, GameInfoFlags::PARAM_SFO | GameInfoFlags::ICON);
	if (!entry.info->Ready(GameInfoFlags::PARAM_SFO)) {
		Busy("Reading game information", [&](const auto &) { entry.info->WaitUntilReady(GameInfoFlags::PARAM_SFO); }, false);
	}
	entry.title = entry.info->GetTitle();
	ini_.GetOrCreateSection("Aliases")->Get(entry.key, &entry.title);
	{
		std::lock_guard<std::mutex> lock(entry.info->lock);
		entry.id = entry.info->id;
		entry.region = entry.info->region;
		entry.customConfig = entry.info->hasConfig;
		entry.ps1 = entry.info->IsPS1NoLock();
	}
	if (requireID && entry.id.empty()) {
		Message("Game information unavailable", "This file has no usable game ID for per-game settings.");
		return false;
	}
	return true;
}

void Launcher::UpdateConfigBadge(Entry *entry) {
	if (!entry || !entry->info) {
		return;
	}
	entry->customConfig = g_Config.HasGameConfig(entry->id);
	std::lock_guard<std::mutex> guard(entry->info->lock);
	entry->info->hasConfig = entry->customConfig;
}

void Launcher::RefreshMetadata() {
	bool changed = false;
	for (Entry &entry : games_) {
		auto info = g_gameInfoCache->TryGetInfo(entry.path, GameInfoFlags::PARAM_SFO, nullptr, TaskPriority::LOW);
		GameInfoMetadata metadata;
		if (!info || !info->TryGetMetadata(&metadata)) {
			continue;
		}
		entry.info = std::move(info);
		ini_.GetOrCreateSection("Aliases")->Get(entry.key, &metadata.title);
		changed |= metadata.title != entry.title;
		entry.title = std::move(metadata.title);
		entry.id = std::move(metadata.id);
		entry.customConfig = metadata.hasConfig;
		entry.region = metadata.region;
		entry.ps1 = metadata.ps1;
		entry.known = !entry.vsh;
	}
	if (changed) {
		FilterLibrary();
	}
}

void Launcher::FilterLibrary() {
	if (view_ == VIEW_STORE) {
		return;
	}
	const std::string previous = !visible_.empty() && selection_ < (int)visible_.size() ? games_[visible_[selection_]].key : "";
	visible_.clear();
	const auto recentPaths = g_recentFiles.GetRecentFiles();
	std::vector<std::string> recent = recentKeys_;
	std::unordered_map<std::string, std::string> gameKeys;
	for (const Entry &entry : games_) {
		gameKeys.emplace(entry.identity, entry.key);
	}
	for (const std::string &path : recentPaths) {
		const std::string identity = StableGameIdentity(Path(path));
		const auto game = gameKeys.find(identity);
		const std::string key = game != gameKeys.end() ? game->second : ArtKey(Path(path));
		if (std::find(recent.begin(), recent.end(), key) == recent.end()) {
			recent.push_back(key);
		}
	}
	for (size_t i = 0; i < games_.size(); ++i) {
		Entry &game = games_[i];
		if (!search_.empty() && Lower(game.title).find(Lower(search_)) == std::string::npos) {
			continue;
		}
		if (view_ == VIEW_FAVORITES && !favorites_.count(game.key)) {
			continue;
		}
		if (view_ == VIEW_RECENT && std::find(recent.begin(), recent.end(), game.key) == recent.end()) {
			continue;
		}
		visible_.push_back((int)i);
	}
	const auto covers = std::count_if(visible_.begin(), visible_.end(), [&](int i) { return games_[i].coverArt && !games_[i].vsh; });
	const bool coversFirst = covers * 2 >= (ptrdiff_t)visible_.size();
	std::stable_sort(visible_.begin(), visible_.end(), [&](int a, int b) {
		if (view_ == VIEW_RECENT) {
			return std::find(recent.begin(), recent.end(), games_[a].key) < std::find(recent.begin(), recent.end(), games_[b].key);
		}
		// The XMB always comes first.
		if (games_[a].vsh != games_[b].vsh) {
			return games_[a].vsh;
		}
		// Box art and wide icons get their own pages, the larger group first.
		if (games_[a].coverArt != games_[b].coverArt) {
			return games_[a].coverArt == coversFirst;
		}
		return Lower(games_[a].title) < Lower(games_[b].title);
	});
	selection_ = std::clamp(selection_, 0, std::max(0, (int)visible_.size() - 1));
	for (size_t i = 0; i < visible_.size(); ++i) {
		if (games_[visible_[i]].key == previous) {
			selection_ = (int)i;
			break;
		}
	}
	LayoutLibrary();
}

void Launcher::LayoutLibrary() {
	wideCards_.resize(visible_.size());
	// The XMB only has a wide icon, so it takes the shape of the games next to it.
	const auto isCover = [&](int i) { return games_[i].coverArt && !games_[i].vsh; };
	for (size_t i = 0; i < visible_.size(); ++i) {
		const Entry &entry = games_[visible_[i]];
		wideCards_[i] = view_ == VIEW_RECENT || !(entry.vsh ? i + 1 < visible_.size() && isCover(visible_[i + 1]) : entry.coverArt);
	}
	grid_ = LayoutLibraryGrid(wideCards_, columns_, rows_, titles_ ? 28.f : 0.f);
	const auto cover = std::find(wideCards_.begin(), wideCards_.end(), false);
	if (cover == wideCards_.end()) {
		return;
	}
	const LibraryCell &cell = grid_.cells[cover - wideCards_.begin()];
	const SDL_Point size{(int)std::ceil(cell.width * fontScale_), (int)std::ceil(cell.height * fontScale_)};
	if (size.x != coverSize_.x || size.y != coverSize_.y) {
		coverSize_ = size;
		for (const Entry &game : games_) {
			DropArtwork(game.key + ".cover");
		}
	}
}

// The recent games are shown by five: one large, and four beside it.
static SDL_FRect RecentRect(int slot) {
	constexpr float top = 118, gap = 18, large = 580, height = 460, width = (WIDTH - MARGIN * 2 - large - gap * 2) / 2;
	if (slot == 0) {
		return {MARGIN, top, large, height};
	}
	return {MARGIN + large + gap + (slot - 1) % 2 * (width + gap), top + (slot - 1) / 2 * ((height - gap) / 2 + gap), width, (height - gap) / 2};
}

SDL_FRect Launcher::CoverRect(int index) const {
	const int count = (int)grid_.cells.size();
	if (index < 0 || index >= count) {
		return {};
	}
	if (view_ == VIEW_RECENT) {
		return RecentRect(index % RECENT_PAGE);
	}
	const LibraryCell &cell = grid_.cells[index];
	return {cell.x, cell.y, cell.width, cell.height};
}

int Launcher::RecentMove(int selection, int direction) const {
	const int count = (int)visible_.size(), first = selection / RECENT_PAGE * RECENT_PAGE;
	std::vector<SDL_FRect> rects;
	for (int i = first; i < std::min(count, first + RECENT_PAGE); ++i) {
		rects.push_back(RecentRect(i - first));
	}
	const int next = first + NearestRect(rects, selection - first, direction);
	if (next == selection && direction == 1 && first + RECENT_PAGE < count) {
		return first + RECENT_PAGE;
	}
	if (next == selection && direction == -1 && first) {
		return first - RECENT_PAGE + 2;
	}
	return next;
}

int Launcher::GridPageOf(int index) const {
	return index >= 0 && index < (int)grid_.cells.size() ? grid_.cells[index].row / rows_ : 0;
}

bool Launcher::GridTopRow(int index) const {
	return index < 0 || index >= (int)grid_.cells.size() || grid_.cells[index].row % rows_ == 0;
}

int Launcher::GridNearestInRow(int selection, int row) const {
	if (row < 0 || row >= grid_.rowCount) {
		return selection;
	}
	auto center = [&](int i) { return grid_.cells[i].x + grid_.cells[i].width / 2; };
	const float target = center(selection);
	int best = selection;
	float distance = 1e9f;
	for (int i = 0; i < (int)grid_.cells.size(); ++i) {
		if (grid_.cells[i].row == row && std::abs(center(i) - target) < distance) {
			distance = std::abs(center(i) - target);
			best = i;
		}
	}
	return best;
}

int Launcher::GridMove(int selection, int direction) const {
	const int count = (int)grid_.cells.size();
	if (count == 0) {
		return 0;
	}
	selection = std::clamp(selection, 0, count - 1);
	if (std::abs(direction) == 1) {
		return std::clamp(selection + direction, 0, count - 1);
	}
	// The last page of box art can end in empty rows.
	const int step = direction > 0 ? 1 : -1;
	for (int row = grid_.cells[selection].row + step; row >= 0 && row < grid_.rowCount; row += step) {
		const int next = GridNearestInRow(selection, row);
		if (next != selection) {
			return next;
		}
	}
	return selection;
}

int Launcher::GridPage(int selection, int direction) const {
	const int count = (int)grid_.cells.size();
	if (count == 0) {
		return 0;
	}
	selection = std::clamp(selection, 0, count - 1);
	const int row = grid_.cells[selection].row, page = row / rows_;
	if (direction < 0 && page == 0) {
		return selection;
	}
	if (direction > 0 && page == (grid_.rowCount - 1) / rows_) {
		return count - 1;
	}
	for (int target = std::min(row + direction * rows_, grid_.rowCount - 1); target >= (page + direction) * rows_; --target) {
		const int next = GridNearestInRow(selection, target);
		if (next != selection) {
			return next;
		}
	}
	return selection;
}

// ".cover" is the custom cover if there is one, ".icon" always the game's own icon.
void Launcher::QueueArtwork(Entry &entry, const char *kind) {
	const std::string key = entry.key + kind;
	if (pendingArt_.count(key) || artwork_.count(key)) {
		return;
	}
	Decode request;
	request.key = key;
	request.revision = artRevisions_[key];
	if (std::string_view(kind) == ".background") {
		request.path = Path(std::string(ART_DIRECTORY) + "/" + key + ".png");
		request.width = 1280;
	} else if (std::string_view(kind) != ".icon") {
		request.path = Path(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png");
		if (std::string_view(kind) == ".cover") {
			request.width = coverSize_.x;
			request.height = coverSize_.y;
		}
	}
	request.gamePath = entry.path.empty() && entry.info ? entry.info->GetFilePath() : entry.path;
	std::unique_lock<std::mutex> guard(decodeMutex_, std::try_to_lock);
	if (!guard.owns_lock() || pendingArt_.size() >= 48) {
		return;
	}
	pendingArt_.insert(key);
	decodeQueue_.push_back(std::move(request));
	decodeWake_.notify_one();
}

SDL_Texture *Launcher::Artwork(Entry &entry, const char *kind) {
	QueueArtwork(entry, kind);
	auto it = artwork_.find(entry.key + kind);
	if (it == artwork_.end()) {
		return nullptr;
	}
	it->second.use = ++use_;
	return it->second.texture;
}

void Launcher::DecodeWorker() {
	SetCurrentThreadName("LauncherArtwork");
	SetCurrentThreadAffinity(ThreadAffinityRole::BACKGROUND);
	for (;;) {
		Decode request;
		{
			std::unique_lock<std::mutex> guard(decodeMutex_);
			decodeWake_.wait(guard, [&] { return stopWorker_ || (!decodeQueue_.empty() && decoded_.size() < MAX_DECODED); });
			if (stopWorker_) {
				return;
			}
			request = std::move(decodeQueue_.front());
			decodeQueue_.pop_front();
		}
		if (!request.url.empty()) {
			std::vector<uint8_t> data;
			if (SteamGridDB_DownloadImage(request.url, &data, &cancelArtwork_) == SteamGridDBResult::OK) {
				request.data.assign(data.begin(), data.end());
			}
		}
		if (!request.path.empty() && File::GetFileSize(request.path) <= 24 * 1024 * 1024) {
			File::ReadBinaryFileToString(request.path, &request.data);
		}
		if (request.data.empty() && !request.gamePath.empty()) {
			if (!request.info) {
				request.path = Path();
				std::lock_guard<std::mutex> guard(decodeMutex_);
				metadataQueue_.push_back(std::move(request));
				continue;
			}
			std::lock_guard<std::mutex> guard(request.info->lock);
			request.data = request.key.find(".background") != std::string::npos ? request.info->pic1.data : request.info->icon.data;
		}
		Pixels pixels;
		pixels.key = request.key;
		pixels.revision = request.revision;
		uint8_t *decoded = DecodeArtwork(request.data, &pixels.width, &pixels.height);
		if (decoded) {
			const float scale = std::min({1.f, (float)request.width / pixels.width, (float)request.height / pixels.height});
			const int w = std::max(1, (int)std::round(pixels.width * scale)), h = std::max(1, (int)std::round(pixels.height * scale));
			if (scale < 1) {
				pixels.data = SwitchPicture::Shrink(decoded, pixels.width, pixels.height, w, h);
			} else {
				pixels.data.assign(decoded, decoded + (size_t)w * h * 4);
			}
			pixels.width = w;
			pixels.height = h;
		}
		free(decoded);
		std::lock_guard<std::mutex> guard(decodeMutex_);
		decoded_.push_back(std::move(pixels));
	}
}

SDL_Texture *Launcher::RemoteImage(const std::string &url) {
	if (url.empty()) {
		return nullptr;
	}
	const std::string key = StringFromFormat("preview-%016llx", (unsigned long long)Hash(url));
	auto found = artwork_.find(key);
	if (found != artwork_.end()) {
		found->second.use = ++use_;
		return found->second.texture;
	}
	if (!pendingArt_.count(key)) {
		std::lock_guard<std::mutex> lock(decodeMutex_);
		if (decodeQueue_.size() < 16) {
			Decode request;
			request.key = key;
			if (startsWith(url, "https://") || startsWith(url, "http://")) {
				request.url = url;
			} else {
				request.path = Path(url);
			}
			pendingArt_.insert(key);
			decodeQueue_.push_front(std::move(request));
			cancelArtwork_ = false;
			decodeWake_.notify_one();
		}
	}
	return nullptr;
}

void Launcher::PumpArtwork() {
	size_t requests = 0;
	{
		std::unique_lock<std::mutex> guard(decodeMutex_, std::try_to_lock);
		if (guard.owns_lock()) {
			requests = std::min<size_t>(metadataQueue_.size(), 8);
		}
	}
	for (size_t i = 0; i < requests; ++i) {
		Decode request;
		{
			std::lock_guard<std::mutex> guard(decodeMutex_);
			request = std::move(metadataQueue_.front());
			metadataQueue_.pop_front();
		}
		if (request.revision != artRevisions_[request.key]) {
			continue;
		}
		const bool background = request.key.find(".background") != std::string::npos;
		const auto imageFlag = background ? GameInfoFlags::PIC1 : GameInfoFlags::ICON;
		GameInfoFlags ready = GameInfoFlags::EMPTY;
		request.info = g_gameInfoCache->TryGetInfo(request.gamePath, GameInfoFlags::PARAM_SFO | imageFlag, &ready,
												   background ? TaskPriority::LOW : TaskPriority::NORMAL);
		std::lock_guard<std::mutex> guard(decodeMutex_);
		if (request.info && (ready & imageFlag)) {
			decodeQueue_.push_back(std::move(request));
			decodeWake_.notify_one();
		} else {
			metadataQueue_.push_back(std::move(request));
		}
	}
	if (!uploading_.key.empty() && uploading_.revision != artRevisions_[uploading_.key]) {
		SDL_DestroyTexture(uploadTexture_);
		uploadTexture_ = nullptr;
		uploading_ = {};
		uploadRow_ = 0;
	}
	if (uploading_.key.empty()) {
		std::unique_lock<std::mutex> guard(decodeMutex_, std::try_to_lock);
		if (!guard.owns_lock() || decoded_.empty()) {
			return;
		}
		uploading_ = std::move(decoded_.front());
		decoded_.pop_front();
		decodeWake_.notify_one();
		if (uploading_.revision != artRevisions_[uploading_.key]) {
			uploading_ = {};
			return;
		}
	}
	if (!uploading_.data.empty()) {
		if (!uploadTexture_) {
			uploadTexture_ =
				SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, uploading_.width, uploading_.height);
			if (uploadTexture_) {
				SDL_SetTextureBlendMode(uploadTexture_, SDL_BLENDMODE_BLEND);
			}
		}
		if (uploadTexture_) {
			const int rows = ArtworkUploadRows(uploading_.width, uploading_.height, uploadRow_, ARTWORK_UPLOAD_BYTES);
			const SDL_Rect rect{0, uploadRow_, uploading_.width, rows};
			if (!SDL_UpdateTexture(uploadTexture_, &rect, uploading_.data.data() + (size_t)uploadRow_ * uploading_.width * 4,
								   uploading_.width * 4)) {
				SDL_DestroyTexture(uploadTexture_);
				uploadTexture_ = nullptr;
			} else {
				uploadRow_ += rows;
				if (uploadRow_ < uploading_.height) {
					return;
				}
			}
		}
	}
	pendingArt_.erase(uploading_.key);
	const size_t bytes = uploadTexture_ ? (size_t)uploading_.width * uploading_.height * 4 : 0;
	artwork_[uploading_.key] = {uploadTexture_, ++use_, bytes};
	artworkBytes_ += bytes;
	uploadTexture_ = nullptr;
	uploading_ = {};
	uploadRow_ = 0;
	while (artwork_.size() > MAX_ARTWORK || artworkBytes_ > MAX_ARTWORK_BYTES) {
		auto victim =
			std::min_element(artwork_.begin(), artwork_.end(), [](const auto &a, const auto &b) { return a.second.use < b.second.use; });
		artworkBytes_ -= victim->second.bytes;
		SDL_DestroyTexture(victim->second.texture);
		artwork_.erase(victim);
	}
}

// Pictures that could not be loaded are asked for again.
void Launcher::RetryArtwork() {
	for (auto it = artwork_.begin(); it != artwork_.end();) {
		it = it->second.texture ? std::next(it) : artwork_.erase(it);
	}
}

void Launcher::DropArtwork(const std::string &key) {
	++artRevisions_[key];
	pendingArt_.erase(key);
	const auto it = artwork_.find(key);
	if (it != artwork_.end()) {
		artworkBytes_ -= it->second.bytes;
		SDL_DestroyTexture(it->second.texture);
		artwork_.erase(it);
	}
}

void Launcher::InvalidateArtwork(Entry &entry) {
	entry.coverArt = File::Exists(Path(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png"));
	for (Entry &game : games_) {
		if (game.key == entry.key) {
			game.coverArt = entry.coverArt;
		}
	}
	for (const char *suffix : {".cover", ".large", ".icon", ".background"}) {
		DropArtwork(entry.key + suffix);
	}
}

void Launcher::Cover(Entry &entry, SDL_FRect rect, bool selected, const char *kind) {
	const float radius = 16;
	if (selected) {
		Ring(rect, radius);
	}
	Round(rect.x, rect.y, rect.w, rect.h, radius, {22, 32, 52, 255});
	SDL_Texture *texture = Artwork(entry, kind);
	if (texture) {
		SDL_SetTextureAlphaMod(texture, 255);
		Picture(texture, rect, radius, false, true);
		if (entry.ps1) {
			const float width = TextWidth("PS1", 15) + 16;
			Round(rect.x + 9, rect.y + rect.h - 33, width, 24, 12, {8, 14, 26, 225});
			Line({rect.x + 9, rect.y + rect.h - 33, width, 24}, "PS1", 15, INK, 0);
		}
	} else {
		Line(rect, entry.ps1 ? "PS1" : "PSP", 32, SOFT, 0);
	}
	if (showRegions_ && entry.region != GameRegion::VSH) {
		Flag(entry.region, rect.x + 10, rect.y + 10);
	}
	if (favorites_.count(entry.key)) {
		Round(rect.x + rect.w - 40, rect.y + rect.h - 40, 30, 30, 15, {8, 14, 26, 225});
		Icon(2, rect.x + rect.w - 25, rect.y + rect.h - 25, 18, ORANGE);
	}
	if (entry.customConfig && badges_) {
		Round(rect.x + rect.w - 40, rect.y + 10, 30, 30, 15, {8, 14, 26, 225});
		Symbol("I_QM_SETTINGS", rect.x + rect.w - 25, rect.y + 25, 22, INK);
	}
}

void Launcher::DrawLibrary() {
	LayoutLibrary();
	Background(LIBRARY_DIM);
	static constexpr const char *labels[] = {"Recent", "All games", "Favorites", "Homebrew store"};
	static constexpr const char *icons[] = {"I_QM_CLOCK", "I_QM_GRID", "I_QM_STAR", "I_QM_DOWNLOAD"};
	std::array<float, TAB_COUNT> widths;
	float total = 10;
	for (int i = 0; i < TAB_COUNT; ++i) {
		const float target = TABS[i] == view_ ? 1.f : 0.f;
		tabOpen_[i] = animations_ ? tabOpen_[i] + (target - tabOpen_[i]) * .25f : target;
		widths[i] = 60 + (TextWidth(labels[TABS[i]], 19) + 16) * tabOpen_[i];
		total += widths[i];
	}
	Round(MARGIN, HEADER_TOP, total, 52, 26, TILE);
	float x = MARGIN + 5;
	for (int i = 0; i < TAB_COUNT; ++i) {
		const int view = TABS[i];
		const bool selected = view == view_;
		const SDL_FRect rect{x, HEADER_TOP + 5, widths[i], 42};
		tabRects_[i] = rect;
		if (selected) {
			Round(rect.x, rect.y, rect.w, rect.h, 21, INK);
		}
		const SDL_Color color = selected ? ON_INK : SOFT;
		Symbol(icons[view], rect.x + 30, rect.y + 21, 28, color);
		Line({rect.x + 52, rect.y, rect.w - 64, rect.h}, labels[view], 19, color);
		x += widths[i];
	}
	Panel(SETTINGS_BUTTON.x, SETTINGS_BUTTON.y, SETTINGS_BUTTON.w, SETTINGS_BUTTON.h, settingsFocus_);
	Symbol("I_QM_SETTINGS", SETTINGS_BUTTON.x + 26, SETTINGS_BUTTON.y + 26, 30, INK);
	if (view_ == VIEW_STORE) {
		DrawStore();
		return;
	}
	if (visible_.empty()) {
		Line({MARGIN, HEIGHT / 2 - 90, WIDTH - MARGIN * 2, 44},
			 SwitchLibrary::IsScanning() ? "Loading game library..."
			 : view_ == VIEW_RECENT	   ? "Nothing played yet"
			 : view_ == VIEW_FAVORITES   ? "No favorites yet"
									   : "No games found",
			 32, INK, 0, false, true);
		Line({MARGIN, HEIGHT / 2 - 36, WIDTH - MARGIN * 2, 30}, "Add game folders in Settings to populate your library.", 20, SOFT, 0);
		Panel(EMPTY_BUTTON.x, EMPTY_BUTTON.y, EMPTY_BUTTON.w, EMPTY_BUTTON.h, !settingsFocus_);
		Line(EMPTY_BUTTON, view_ == VIEW_ALL ? "Settings" : "All games", 20, INK, 0);
		return;
	}
	const int count = (int)visible_.size();
	if (view_ == VIEW_RECENT) {
		const int first = selection_ / RECENT_PAGE * RECENT_PAGE;
		for (int i = first; i < std::min(count, first + RECENT_PAGE); ++i) {
			Entry &entry = games_[visible_[i]];
			const SDL_FRect rect = RecentRect(i - first);
			const bool selected = i == selection_ && !settingsFocus_;
			if (i == first) {
				GameCard(entry, rect, selected, false);
				continue;
			}
			if (selected) {
				Ring(rect, 22);
			}
			Round(rect.x, rect.y, rect.w, rect.h, 22, selected ? TILE_FOCUSED : TILE);
			const SDL_FRect picture{rect.x, rect.y, rect.w, rect.h - 52};
			if (SDL_Texture *icon = Artwork(entry, ".icon")) {
				SDL_SetTextureAlphaMod(icon, 255);
				Picture(icon, picture, 22, true, false);
			} else {
				Line(picture, entry.ps1 ? "PS1" : "PSP", 32, SOFT, 0);
			}
			if (showRegions_ && entry.region != GameRegion::VSH) {
				Flag(entry.region, rect.x + 14, rect.y + 14);
			}
			Line({rect.x + 18, rect.y + rect.h - 52, rect.w - 36, 52}, entry.title, 19, INK, -1, selected);
		}
		const int pages = (count + RECENT_PAGE - 1) / RECENT_PAGE;
		for (int i = 0; pages > 1 && i < pages; ++i) {
			const bool current = i == selection_ / RECENT_PAGE;
			Round(WIDTH / 2 - pages * 9 + i * 18, 602, 10, 10, 5, current ? INK : SDL_Color{180, 197, 216, 90});
		}
		for (int i = first + RECENT_PAGE; i < std::min(count, first + RECENT_PAGE * 2); ++i) {
			QueueArtwork(games_[visible_[i]], ".icon");
		}
		return;
	}
	const int page = GridPageOf(selection_);
	int first = selection_, last = selection_;
	while (first > 0 && GridPageOf(first - 1) == page) {
		--first;
	}
	while (last < count && GridPageOf(last) == page) {
		++last;
	}
	for (int i = first; i < last; ++i) {
		Entry &entry = games_[visible_[i]];
		const SDL_FRect rect = CoverRect(i);
		const bool selected = i == selection_ && !settingsFocus_;
		Cover(entry, rect, selected, wideCards_[i] && entry.coverArt ? ".icon" : ".cover");
		if (titles_) {
			Line({rect.x - 4, rect.y + rect.h + 3, rect.w + 8, 27}, entry.title, wideCards_[i] ? 18 : 16, selected ? INK : SOFT, 0, selected);
		}
	}
	for (int i = last; i < count && GridPageOf(i) == page + 1; ++i) {
		QueueArtwork(games_[visible_[i]], ".cover");
	}
}

void Launcher::RenderLibrary() {
	DrawLibrary();
	if (settingsFocus_) {
		Footer("A  Open        B  Back");
	} else if (view_ == VIEW_STORE) {
		if (installing_ >= 0) {
			Footer(g_GameManager.GetState() == GameManagerState::DOWNLOADING ? "B  Cancel" : "Please wait...");
		} else if (storeState_ == StoreState::READY) {
			Footer(products_[storeSelection_].installed ? "A  Launch        Y  Details        +  Settings        B  Quit"
														: "A  Install        Y  Details        +  Settings        B  Quit");
		} else {
			Footer(storeState_ == StoreState::FAILED ? "A  Retry        +  Settings        B  Quit"
													 : "+  Settings        B  Quit");
		}
	} else if (visible_.empty()) {
		Footer("A  Open        B  Quit");
	} else {
		Footer();
	}
	const bool preview = running_ && result_.action == Action::Unavailable && !settingsFocus_ && view_ != VIEW_STORE && !visible_.empty();
	Present(preview ? games_[visible_[selection_]].path : Path());
}

void Launcher::InitAudio() {
	const SDL_AudioSpec deviceSpec{SDL_AUDIO_S16, 2, 48000};
	audioDevice_ = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &deviceSpec);
	if (!audioDevice_) {
		return;
	}
	auto bindStream = [&](const SDL_AudioSpec &spec) -> SDL_AudioStream * {
		SDL_AudioStream *stream = SDL_CreateAudioStream(&spec, nullptr);
		if (stream && !SDL_BindAudioStream(audioDevice_, stream)) {
			SDL_DestroyAudioStream(stream);
			return nullptr;
		}
		return stream;
	};
	audio_ = bindStream(deviceSpec);
	// Mixed when it's needed, so a slow frame can't interrupt a sound.
	if (audio_) {
		SDL_SetAudioStreamGetCallback(
			audio_,
			[](void *, SDL_AudioStream *stream, int additional, int) {
				constexpr int bufferFrames = 1024, frameBytes = sizeof(int16_t) * 2;
				for (int frames = additional / frameBytes; frames > 0 && g_BackgroundAudio.SFX().HasActivePlays(); frames -= bufferFrames) {
					const int count = std::min(frames, bufferFrames);
					int16_t samples[bufferFrames * 2]{};
					g_BackgroundAudio.SFX().Mix(samples, count, 48000);
					SDL_PutAudioStreamData(stream, samples, count * frameBytes);
				}
			},
			nullptr);
	}
	previewStream_ = bindStream({SDL_AUDIO_S16, 2, BackgroundAudio::PREVIEW_SAMPLE_RATE});
}

void Launcher::UpdateGamePreview(const Path &path) {
	if (!previewStream_) {
		return;
	}
	const Path noGame;
	const Path &game = playGamePreview_ && g_Config.iGamePreviewVolume > 0 ? path : noGame;
	if (game != previewPath_) {
		SDL_ClearAudioStream(previewStream_);
		previewAudio_.SetGame(game);
		previewPath_ = game;
	}
	if (game.empty()) {
		return;
	}

	previewAudio_.Update();
	// Keep enough PCM queued for SDL's audio thread without leaving a long tail on selection changes.
	constexpr int framesPerBuffer = 2048;
	constexpr int frameBytes = sizeof(int16_t) * 2;
	const int queued = SDL_GetAudioStreamQueued(previewStream_);
	if (queued < 0 || queued >= framesPerBuffer * frameBytes) {
		return;
	}
	const int frames = framesPerBuffer - queued / frameBytes;
	int16_t samples[framesPerBuffer * 2];
	if (previewAudio_.ReadPreview(samples, frames)) {
		const float gain = Volume100ToMultiplier(g_Config.iGamePreviewVolume);
		if (gain < 0.999f) {
			for (int i = 0; i < frames * 2; ++i) {
				samples[i] = (int16_t)std::clamp((int)std::lround(samples[i] * gain), -32768, 32767);
			}
		}
		SDL_PutAudioStreamData(previewStream_, samples, frames * frameBytes);
	}
}

void Launcher::Sound(int direction) {
	if (!audio_ || !g_Config.bUISound || g_Config.iUIVolume <= 0) {
		return;
	}
	const UI::UISound sound = direction < 0 ? UI::UISound::BACK : direction > 0 ? UI::UISound::CONFIRM : UI::UISound::SELECT;
	g_BackgroundAudio.SFX().Play(sound, Volume100ToMultiplier(g_Config.iUIVolume));
}

bool Launcher::Poll(SDL_Event *event, bool horizontalStick) {
	pageDirection_ = 0;
	auto stickEvent = [&] {
		const int direction = stickNavigation_.Next(SDL_GetTicks(), horizontalStick);
		if (!direction) {
			return false;
		}
		inputAt_ = SDL_GetTicks();
		*event = {};
		event->type = SDL_EVENT_KEY_DOWN;
		event->key.key = direction == -2 ? SDLK_UP : direction == 2 ? SDLK_DOWN : direction == -1 ? SDLK_LEFT : SDLK_RIGHT;
		return true;
	};
	if (!SDL_PollEvent(event)) {
		if (repeatDirection_ && SDL_GetTicks() >= repeatAt_) {
			*event = {};
			event->type = SDL_EVENT_KEY_DOWN;
			event->key.key = repeatKey_;
			event->key.repeat = true;
			repeatAt_ = SDL_GetTicks() + NAV_REPEAT_INTERVAL_MS;
			inputAt_ = SDL_GetTicks();
			return true;
		}
		return stickEvent();
	}
	inputAt_ = SDL_GetTicks();
	SDL_ConvertEventToRenderCoordinates(renderer_, event);
	if (event->type == SDL_EVENT_QUIT) {
		running_ = false;
	}
	if (event->type == SDL_EVENT_GAMEPAD_ADDED) {
		pads_[event->gdevice.which] = SDL_OpenGamepad(event->gdevice.which);
	} else if (event->type == SDL_EVENT_GAMEPAD_REMOVED) {
		auto it = pads_.find(event->gdevice.which);
		if (it != pads_.end()) {
			SDL_CloseGamepad(it->second);
			pads_.erase(it);
		}
		libraryTriggers_.erase(event->gdevice.which);
		repeatDirection_ = 0;
	}
	if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
		(event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || event->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
		const size_t trigger = event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? 0 : 1;
		if (TriggerPressed(event->gaxis.value, libraryTriggers_[event->gaxis.which][trigger])) {
			pageDirection_ = trigger ? 1 : -1;
		}
	}
	if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
		(event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY)) {
		stickNavigation_.Axis(event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX, event->gaxis.value);
		stickEvent();
	}
	if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
		const SDL_Keycode keys[] = {SDLK_UP, SDLK_DOWN, SDLK_LEFT, SDLK_RIGHT};
		if (event->gbutton.button >= SDL_GAMEPAD_BUTTON_DPAD_UP && event->gbutton.button <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
			repeatKey_ = keys[event->gbutton.button - SDL_GAMEPAD_BUTTON_DPAD_UP];
			repeatDirection_ = 1;
			repeatAt_ = SDL_GetTicks() + NAV_REPEAT_DELAY_MS;
		}
	} else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
		repeatDirection_ = 0;
	}
	return true;
}

bool Launcher::Button(const SDL_Event &event, SDL_GamepadButton button, SDL_Keycode key) const {
	return (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && event.gbutton.button == button) ||
		   (event.type == SDL_EVENT_KEY_DOWN && event.key.key == key);
}

bool Launcher::Confirm(const SDL_Event &event) const { return Button(event, SDL_GAMEPAD_BUTTON_EAST, SDLK_RETURN); }
bool Launcher::Back(const SDL_Event &event) const { return Button(event, SDL_GAMEPAD_BUTTON_SOUTH, SDLK_ESCAPE); }
bool Launcher::Menu(const SDL_Event &event) const { return Button(event, SDL_GAMEPAD_BUTTON_WEST, SDLK_Y); }

int Launcher::Navigate(const SDL_Event &event) {
	if (Button(event, SDL_GAMEPAD_BUTTON_DPAD_UP, SDLK_UP)) {
		return -2;
	}
	if (Button(event, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDLK_DOWN)) {
		return 2;
	}
	if (Button(event, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDLK_LEFT)) {
		return -1;
	}
	if (Button(event, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDLK_RIGHT)) {
		return 1;
	}
	return 0;
}

int Launcher::Rows(UiText rawtitle, const std::function<std::vector<Row>()> &build, int initial, RowPage page) {
	const std::string title((std::string_view)rawtitle);
	// In the settings, the categories are on the left and this page beside them.
	Rail *const rail = rail_;
	const bool root = rail && rail->depth == 0;
	const bool hasPreview = page.preview || !page.imageUrl.empty();
	constexpr float rowHeight = 50, headingHeight = 34, groupGap = 14, inset = 10, textInset = 16, arrowWidth = 34;
	constexpr int textSize = 20;
	const float panelX = rail ? RAIL_PANEL : hasPreview ? 378.f : MARGIN;
	SDL_FRect panel{panelX, TOP, WIDTH - MARGIN - panelX, PANEL_HEIGHT};
	const float listX = panel.x + 14, listWidth = panel.w - 28;
	int selection = initial >= 0 ? initial : rowSelections_[title];
	std::vector<Row> rows;
	std::vector<float> tops;
	// The rows in the panel: all but a button row.
	int listCount = 0;
	SDL_FRect button{};
	constexpr float buttonHeight = 58, statusHeight = 34;
	float contentHeight = 0, scroll = -1, scrollTarget = 0;
	uint64_t refreshAt = 0;
	float touchStart = 0, touchScroll = 0;
	// The list follows the selection, until a finger moves it.
	bool follow = true, dragged = false;
	const SDL_FRect *const outerDropdown = std::exchange(dropdown_, nullptr);
	const std::function<void()> outerBackdrop = backdrop_;
	if (rail) {
		++rail->depth;
	}
	auto finish = [&](int result) {
		rowSelections_[title] = selection;
		stickNavigation_.Reset();
		repeatDirection_ = 0;
		dropdown_ = outerDropdown;
		backdrop_ = outerBackdrop;
		if (rail) {
			--rail->depth;
			rail->left = rail->left || (root && rail->jump < 0);
		}
		return result;
	};
	auto startsGroup = [&](int i) { return i == 0 || i == page.sectionStart || rows[i].group; };
	auto heading = [&](int i) { return i == 0 ? page.firstSection : i == page.sectionStart ? page.secondSection : std::string_view(); };
	auto layout = [&] {
		listCount = (int)rows.size() - (!rows.empty() && rows.back().button ? 1 : 0);
		tops.resize(rows.size());
		float y = inset;
		for (int i = 0; i < listCount; ++i) {
			y += (i && startsGroup(i) ? groupGap : 0) + (heading(i).empty() ? 0 : headingHeight);
			tops[i] = y;
			y += rowHeight;
		}
		contentHeight = y + inset;
		if (listCount == (int)rows.size()) {
			panel.h = rail ? PANEL_HEIGHT : std::min(PANEL_HEIGHT, contentHeight);
			return;
		}
		// The panel hugs its rows, and the button is right below it.
		panel.h = std::min(PANEL_HEIGHT - buttonHeight - statusHeight - 20, contentHeight);
		const float width = std::min(500.f, panel.w - 40);
		button = {panel.x + (panel.w - width) / 2, panel.y + panel.h + 20, width, buttonHeight};
	};
	auto rowY = [&](int i) { return panel.y + tops[i] - scroll; };
	// The value of a row that left and right change, between its arrows.
	auto valueBox = [&](int i) {
		const float width = std::clamp(TextWidth(rows[i].value, textSize) + 2, 104.f, listWidth * .45f);
		return SDL_FRect{listX + listWidth - 8 - arrowWidth - width, rowY(i), width, rowHeight};
	};
	auto updateScroll = [&] {
		const float last = std::max(0.f, contentHeight - panel.h);
		if (follow && selection < listCount) {
			const float above = startsGroup(selection) ? headingHeight + inset : rowHeight * .7f;
			const float below = rowHeight + (selection + 1 == (int)rows.size() ? inset : rowHeight * .7f);
			scrollTarget = std::clamp(scrollTarget, tops[selection] + below - panel.h, tops[selection] - above);
		}
		scrollTarget = std::clamp(scrollTarget, 0.f, last);
		scroll = scroll < 0 || !animations_ || dragged || std::abs(scrollTarget - scroll) < .5f ? scrollTarget : scroll + (scrollTarget - scroll) * .35f;
	};
	auto draw = [&] {
		Background(PAGE_DIM);
		if (rail) {
			DrawRail(root ? std::string_view() : std::string_view(title));
		} else {
			PageHeader(title, page.eyebrow.empty() && page.preview ? std::string_view(page.preview->title) : Tr(page.eyebrow), page.context);
		}
		if (hasPreview) {
			SDL_FRect picture{MARGIN + 20, TOP + 20, 260, 390};
			auto *image = page.preview ? nullptr : RemoteImage(page.imageUrl);
			float width = 0, height = 0;
			if (image && SDL_GetTextureSize(image, &width, &height)) {
				picture.h = std::min(picture.h, std::round(picture.w * height / width));
			}
			Panel(MARGIN, TOP, picture.w + 40, picture.h + 40);
			if (page.preview) {
				Cover(*page.preview, picture, false, ".large");
			} else if (image) {
				SDL_SetTextureAlphaMod(image, 255);
				Picture(image, picture, 12, false, true);
			}
		}
		Round(panel.x, panel.y, panel.w, panel.h, 22, TILE);
		const bool focused = !rail || rail->focus == Rail::PAGE;
		if (listCount < (int)rows.size()) {
			const bool selected = focused && selection == listCount;
			Round(button.x, button.y, button.w, button.h, 14, selected ? INK : TILE);
			if (!selected) {
				Round(button.x, button.y, button.w, button.h, 14, {255, 255, 255, 12});
			}
			Line(button, rows[listCount].label, textSize, selected ? ON_INK : INK, 0, selected);
			Line({panel.x, button.y + buttonHeight + 6, panel.w, statusHeight - 6}, rows[listCount].value, 17, selected ? INK : SOFT, 0);
		}
		const Clip clip(renderer_, {panel.x, panel.y + 4, panel.w, panel.h - 8});
		for (int begin = 0; begin < listCount;) {
			int end = begin + 1;
			while (end < listCount && !startsGroup(end)) {
				++end;
			}
			const float titleHeight = heading(begin).empty() ? 0 : headingHeight;
			Round(listX, rowY(begin) - titleHeight, listWidth, (end - begin) * rowHeight + titleHeight, 14, {255, 255, 255, 12});
			if (titleHeight) {
				Line({listX + textInset, rowY(begin) - titleHeight + 3, listWidth - textInset * 2, titleHeight}, Tr(heading(begin)), 16, SOFT);
			}
			begin = end;
		}
		for (int i = 0; i < listCount; ++i) {
			const Row &row = rows[i];
			const float y = rowY(i), middle = y + rowHeight / 2;
			if (y + rowHeight < panel.y || y > panel.y + panel.h) {
				continue;
			}
			const bool selected = focused && i == selection;
			if (selected) {
				Round(listX, y, listWidth, rowHeight, 14, INK);
			}
			const SDL_Color labelColor = !row.enabled ? DISABLED : selected ? ON_INK : INK;
			const SDL_Color valueColor = !row.enabled ? DISABLED : selected ? ON_INK : row.valueColor.a ? row.valueColor : SOFT;
			float left = listX + textInset, right = listX + listWidth - textInset;
			if (row.icon) {
				Symbol(row.icon, left + 13, middle, 28, labelColor);
				left += 38;
			}
			if (row.toggle) {
				Switch(right, middle, 30, row.toggle->on, row.enabled, ROW_SWITCH);
				right -= 72;
			} else if (row.stepped) {
				const SDL_FRect box = valueBox(i);
				Symbol("I_QM_BACK", box.x - arrowWidth / 2, middle, 22, valueColor);
				Symbol("I_QM_NEXT", box.x + box.w + arrowWidth / 2, middle, 22, valueColor);
				Line(box, row.value, textSize, selected || !row.enabled ? valueColor : INK, 0, selected);
				right = box.x - arrowWidth - 8;
			} else if (row.OpensPage() || (row.change && row.enabled && !row.icon)) {
				Symbol("I_QM_NEXT", right - 7, middle, 22, valueColor);
				right -= 24;
			}
			if (!row.toggle && !row.stepped && (row.opens || !row.OpensPage()) && !row.value.empty()) {
				const float width = std::min(TextWidth(row.value, textSize) + 2, listWidth * .55f);
				Line({right - width, y, width, rowHeight}, row.value, textSize, valueColor, 1, selected);
				right -= width + 20;
			}
			Line({left, y, right - left, rowHeight}, row.label, textSize, labelColor, -1, selected);
		}
		if (contentHeight > panel.h) {
			const float track = panel.h - 28, thumb = std::max(24.f, track * panel.h / contentHeight);
			Round(panel.x + panel.w - 9, panel.y + 14 + (track - thumb) * scroll / (contentHeight - panel.h), 4, thumb, 2, ACCENT);
		}
	};
	repeatDirection_ = 0;
	while (Frame()) {
		if ((page.close && page.close()) || (rail && (rail->jump >= 0 || rail->left))) {
			return finish(-1);
		}
		if (rows.empty() || SDL_GetTicks() >= refreshAt) {
			rows = build();
			refreshAt = SDL_GetTicks() + 500;
		}
		if (rows.empty()) {
			Message(title, "No entries available.");
			return finish(-1);
		}
		const int count = (int)rows.size();
		selection = std::clamp(selection, 0, count - 1);
		layout();
		updateScroll();
		backdrop_ = draw;
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				Sound(-1);
				if (root && rail->focus != Rail::CATEGORIES) {
					rail->focus = Rail::CATEGORIES;
					continue;
				}
				if (rail && rail->focus == Rail::CATEGORIES) {
					rail->left = true;
				}
				return finish(-1);
			}
			const int direction = Navigate(event);
			bool activate = Confirm(event);
			if (rail) {
				const int step = Button(event, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDLK_Q)		? -1
								 : Button(event, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDLK_E) ? 1
																							: 0;
				const int vertical = rail->focus == Rail::CATEGORIES && std::abs(direction) == 2 ? direction / 2 : 0;
				if (step || vertical) {
					const int categories = (int)rail->categories.size();
					Sound(0);
					rail->jump = (rail->selected + step + vertical + categories) % categories;
					return finish(-1);
				}
				if (rail->focus == Rail::CATEGORIES) {
					if (direction == 1 || activate) {
						rail->focus = Rail::PAGE;
						Sound(0);
					}
					if (direction || activate) {
						continue;
					}
				} else if (rail->focus == Rail::SCOPE) {
					if (direction == 2) {
						rail->focus = Rail::PAGE;
					} else if (activate || std::abs(direction) == 1) {
						ChooseScope(direction ? direction < 0 : !rail->ownSettings);
						break;
					}
					if (direction) {
						continue;
					}
				} else if (direction == -2 && selection == 0 && root && rail->entry) {
					rail->focus = Rail::SCOPE;
					Sound(0);
					continue;
				} else if (direction == -1 && (!rows[selection].stepped || !rows[selection].enabled)) {
					rail->focus = Rail::CATEGORIES;
					Sound(0);
					continue;
				}
			}
			if (std::abs(direction) == 2) {
				selection = (selection + (direction > 0 ? 1 : -1) + count) % count;
				follow = true;
				Sound(0);
			}
			if (event.type == SDL_EVENT_MOUSE_WHEEL) {
				selection = std::clamp(selection - (int)event.wheel.y, 0, count - 1);
				follow = true;
			}
			if (event.type == SDL_EVENT_FINGER_DOWN) {
				touchStart = event.tfinger.y;
				touchScroll = scroll;
				dragged = false;
			}
			if (event.type == SDL_EVENT_FINGER_MOTION && (dragged || std::abs(event.tfinger.y - touchStart) > 14)) {
				dragged = true;
				follow = false;
				scrollTarget = std::clamp(touchScroll + touchStart - event.tfinger.y, 0.f, std::max(0.f, contentHeight - panel.h));
				scroll = scrollTarget;
				while (selection + 1 < listCount && rowY(selection) < panel.y) {
					++selection;
				}
				while (selection > 0 && selection < listCount && rowY(selection) + rowHeight > panel.y + panel.h) {
					--selection;
				}
			}
			int step = rows[selection].stepped && page.horizontalChanges && std::abs(direction) == 1 ? direction : 0;
			if (event.type == SDL_EVENT_MOUSE_BUTTON_UP || (event.type == SDL_EVENT_FINGER_UP && !dragged)) {
				const bool finger = event.type == SDL_EVENT_FINGER_UP;
				const SDL_FPoint point{finger ? event.tfinger.x : event.button.x, finger ? event.tfinger.y : event.button.y};
				if (rail && rail->entry && SDL_PointInRectFloat(&point, &rail->scopeRect)) {
					ChooseScope(point.x < rail->scopeMiddle);
					break;
				}
				if (point.y < TOP - 8 || point.y >= FOOTER_TOP) {
					return finish(-1);
				}
				if (rail && point.x < RAIL_PANEL) {
					const int hit = (int)((point.y - TOP) / RAIL_PITCH);
					if (point.x >= MARGIN && hit >= 0 && hit < (int)rail->categories.size() && (hit != rail->selected || !root)) {
						Sound(0);
						rail->focus = Rail::PAGE;
						rail->jump = hit;
						return finish(-1);
					}
					continue;
				}
				if (listCount < count && SDL_PointInRectFloat(&point, &button)) {
					selection = listCount;
					activate = true;
					if (rail) {
						rail->focus = Rail::PAGE;
					}
				}
				for (int hit = 0; hit < listCount && !activate && point.x >= listX && point.x < listX + listWidth; ++hit) {
					if (point.y < std::max(panel.y, rowY(hit)) || point.y >= rowY(hit) + rowHeight) {
						continue;
					}
					selection = hit;
					activate = true;
					if (rail) {
						rail->focus = Rail::PAGE;
					}
					if (rows[hit].stepped && page.horizontalChanges) {
						const SDL_FRect box = valueBox(hit);
						step = point.x >= box.x + box.w ? 1 : point.x >= box.x - arrowWidth && point.x < box.x ? -1 : 0;
					}
					break;
				}
			}
			const SDL_FRect anchor = selection < listCount ? SDL_FRect{listX, rowY(selection), listWidth, rowHeight} : button;
			if (page.input) {
				dropdown_ = &anchor;
				const bool handled = page.input(selection, event);
				dropdown_ = nullptr;
				if (handled) {
					refreshAt = 0;
					break;
				}
			}
			Row &row = rows[selection];
			if (page.hints.empty() && row.HasInfo() && Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
				Message(row.label, !row.description.empty() ? row.description
								   : title == row.label		? row.value
															: StringFromFormat(Tr("%s\n\n%s\nCurrent value: %s").data(), title.c_str(),
																			   row.label.c_str(), row.value.c_str()));
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_WEST, SDLK_Y) && row.reset) {
				row.reset();
				refreshAt = 0;
			}
			if ((activate || step) && row.enabled) {
				if (!row.change) {
					Sound(1);
					return finish(selection);
				}
				dropdown_ = &anchor;
				row.change(step);
				dropdown_ = nullptr;
				refreshAt = 0;
				Sound(1);
				break;
			}
		}
		if (rail && (rail->jump >= 0 || rail->left)) {
			continue;
		}
		draw();
		std::string hints = page.hints;
		if (rail && rail->focus != Rail::PAGE) {
			hints = rail->focus == Rail::SCOPE ? "A  Change        B  Back" : "A  Open        B  Back";
		} else if (hints.empty()) {
			const Row &row = rows[selection];
			hints = "A  " + std::string(Tr(!row.change ? "Select" : row.OpensPage() ? "Open" : row.toggle ? "Change" : "Select"));
			if (row.HasInfo()) {
				hints += "        X  " + std::string(Tr("Info"));
			}
			if (row.reset) {
				hints += "        Y  " + std::string(Tr("Reset"));
			}
			hints += "        B  " + std::string(Tr("Back"));
		}
		Footer(hints);
		Present();
	}
	return finish(-1);
}

// The settings' header and categories. page is the title of a page inside a category, if one is open.
void Launcher::DrawRail(std::string_view page) {
	Rail &rail = *rail_;
	const std::string_view category = Tr(rail.categories[rail.selected].label);
	if (page.empty()) {
		PageHeader("Settings", rail.entry ? std::string_view(rail.entry->title) : Tr("All games"));
	} else {
		PageHeader(page, category);
	}
	rail.scopeRect = {};
	if (rail.entry && page.empty()) {
		const std::string_view labels[] = {Tr("This game"), Tr("All games")};
		const float widths[] = {TextWidth(labels[0], 18) + 44, TextWidth(labels[1], 18) + 44};
		const SDL_FRect box{WIDTH - MARGIN - widths[0] - widths[1] - 10, HEADER_TOP, widths[0] + widths[1] + 10, 52};
		Panel(box.x, box.y, box.w, box.h, rail.focus == Rail::SCOPE);
		rail.scopeRect = box;
		rail.scopeMiddle = box.x + 5 + widths[0];
		for (int i = 0; i < 2; ++i) {
			const SDL_FRect choice{i ? rail.scopeMiddle : box.x + 5, box.y + 5, widths[i], 42};
			const bool selected = (i == 0) == rail.ownSettings;
			if (selected) {
				Round(choice.x, choice.y, choice.w, choice.h, 21, INK);
			}
			Line(choice, labels[i], 18, selected ? ON_INK : SOFT, 0);
		}
	}
	static const SDL_Color colors[] = {BLUE, RED, GREEN, ORANGE, VIOLET};
	for (int i = 0; i < (int)rail.categories.size(); ++i) {
		const SDL_FRect tile{MARGIN, TOP + i * RAIL_PITCH, RAIL_PANEL - MARGIN - 20, RAIL_PITCH - 6};
		const bool selected = i == rail.selected, focused = selected && rail.focus == Rail::CATEGORIES;
		Round(tile.x, tile.y, tile.w, tile.h, 14, focused ? INK : selected ? TILE_SELECTED : TILE);
		Symbol(rail.categories[i].icon, tile.x + 29, tile.y + tile.h / 2, 28, focused ? ON_INK : colors[i % std::size(colors)]);
		const std::string_view label = Tr(rail.categories[i].label);
		int size = 19;
		while (size > 15 && TextWidth(label, size) > tile.w - 67) {
			--size;
		}
		Line({tile.x + 55, tile.y, tile.w - 67, tile.h}, label, size, focused ? ON_INK : INK, -1, selected);
	}
}

// The settings as they would be saved.
static std::string SettingsText(bool gameOnly) {
	std::map<std::string, Section> sections;
	for (const auto &ref : Config::GetSettings()) {
		if (!gameOnly || ref.setting->PerGame()) {
			ref.setting->WriteToIniSection(ref.block, &sections[std::string(ref.section)]);
		}
	}
	std::string text;
	for (const auto &[name, section] : sections) {
		for (const auto &[key, value] : section.ToMap()) {
			text += name + "/" + key + "=" + value + "\n";
		}
	}
	for (const auto &[key, value] : g_Config.mPostShaderSetting) {
		text += key + "=" + StringFromFormat("%f", value) + "\n";
	}
	for (const std::string &shader : g_Config.vPostShaderNames) {
		text += shader + "\n";
	}
	IniFile controls;
	KeyMap::SaveToIni(controls);
	for (const auto &[key, value] : controls.GetOrCreateSection("ControlMapping")->ToMap()) {
		text += key + "=" + value + "\n";
	}
	return text;
}

// "This game" or "All games" in a game's settings. All games means it has none of its own.
void Launcher::ChooseScope(bool ownSettings) {
	Rail &rail = *rail_;
	if (ownSettings == rail.ownSettings) {
		return;
	}
	const bool unchanged = gameConfig_.isNew && gameConfig_.gameSettings == SettingsText(true);
	if (!ownSettings && g_Config.HasGameConfig(rail.entry->id) && !unchanged && !Ask("Clear game settings?", rail.entry->title, "Clear")) {
		return;
	}
	Sound(1);
	rail.ownSettings = ownSettings;
	rail.clearSettings = !ownSettings;
	rail.jump = rail.selected;
}

// Shows one category at a time, until one is left with the back button.
void Launcher::SettingsPages(Rail pages) {
	const std::string key = pages.entry ? "Game settings" : "Settings";
	const Restore rail(rail_, &pages);
	const int last = (int)pages.categories.size() - 1;
	pages.selected = std::clamp(rowSelections_[key], 0, last);
	int previous = pages.selected;
	bool gameConfigOpen = false;
	while (Frame()) {
		if (pages.entry && pages.ownSettings && !gameConfigOpen) {
			gameConfigOpen = BeginGameConfig(*pages.entry);
			if (!gameConfigOpen) {
				break;
			}
		}
		pages.jump = -1;
		pages.left = false;
		pages.categories[pages.selected].open();
		if (std::exchange(pages.clearSettings, false)) {
			if (std::exchange(gameConfigOpen, false)) {
				EndGameConfig(*pages.entry);
			}
			g_Config.DeleteGameConfig(pages.entry->id);
			UpdateConfigBadge(pages.entry);
		} else if (pages.entry && !gameConfigOpen && g_Config.HasGameConfig(pages.entry->id)) {
			// Cheats and texture packs always belong to the game.
			pages.ownSettings = true;
		}
		if (pages.jump < 0) {
			if (pages.left || previous == pages.selected) {
				break;
			}
			// The page couldn't be opened.
			pages.selected = previous;
			continue;
		}
		previous = std::exchange(pages.selected, pages.jump);
	}
	if (gameConfigOpen) {
		EndGameConfig(*pages.entry);
	}
	if (pages.updateAchievements) {
		Achievements::UpdateSettings();
	}
	rowSelections_[key] = pages.selected;
}

bool Launcher::Prompt(UiText rawtitle, std::string *value, bool password) {
	const std::string_view title = rawtitle;
	SwkbdConfig keyboard{};
	if (R_FAILED(swkbdCreate(&keyboard, 0))) {
		return false;
	}
	if (password) {
		swkbdConfigMakePresetPassword(&keyboard);
	} else {
		swkbdConfigMakePresetDefault(&keyboard);
	}
	swkbdConfigSetHeaderText(&keyboard, std::string(title).c_str());
	swkbdConfigSetInitialText(&keyboard, value->c_str());
	std::array<char, 2048> text{};  // up to 500 characters of three bytes
	::Result rc = swkbdShow(&keyboard, text.data(), text.size());
	swkbdClose(&keyboard);
	repeatDirection_ = 0;
	if (R_FAILED(rc)) {
		return false;
	}
	*value = text.data();
	return true;
}

// danger is what Yes does, if that can't be undone. It's red, and isn't selected at first.
bool Launcher::Ask(UiText rawtitle, UiText rawmessage, const char *danger) {
	const std::string title((std::string_view)rawtitle), message((std::string_view)rawmessage);
	constexpr float width = 620, inset = 26, buttonHeight = 56;
	const auto lines = Wrap(message, width - inset * 2, 20);
	const int lineCount = std::min(8, (int)lines.size());
	const float height = 92 + lineCount * 30 + 18 + buttonHeight + inset;
	const float buttonWidth = (width - inset * 2 - 12) / 2;
	const SDL_FRect box{std::round((WIDTH - width) / 2), std::round((HEIGHT - height) / 2), width, height};
	const SDL_FRect no{box.x + inset, box.y + height - buttonHeight - inset, buttonWidth, buttonHeight};
	const SDL_FRect yes{no.x + buttonWidth + 12, no.y, buttonWidth, buttonHeight};
	bool choice = !danger;
	auto finish = [&](bool result) {
		stickNavigation_.Reset();
		repeatDirection_ = 0;
		return result;
	};
	repeatDirection_ = 0;
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				return finish(false);
			}
			if (Confirm(event)) {
				return finish(choice);
			}
			if (const int direction = Navigate(event); std::abs(direction) == 1) {
				choice = direction > 0;
				Sound(0);
			}
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const SDL_FPoint point{event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x,
									   event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y};
				if (SDL_PointInRectFloat(&point, &yes)) {
					return finish(true);
				}
				if (SDL_PointInRectFloat(&point, &no)) {
					return finish(false);
				}
			}
		}
		Popup(width, height);
		Line({box.x + inset, box.y + 22, width - inset * 2, 40}, title, 25, INK, -1, true, true);
		for (int i = 0; i < lineCount; ++i) {
			Text(box.x + inset, box.y + 80 + i * 30, lines[i], 20, SOFT);
		}
		auto button = [&](SDL_FRect rect, UiText label, const char *icon, bool selected, SDL_Color color) {
			Round(rect.x, rect.y, rect.w, rect.h, 14, selected ? INK : SDL_Color{255, 255, 255, 16});
			color = selected ? ON_INK : color;
			const float space = danger ? 34 : 0, width = std::min(TextWidth(label, 20) + 2, rect.w - 24 - space);
			const float x = std::round(rect.x + (rect.w - width - space) / 2);
			if (danger) {
				Symbol(icon, x + 13, rect.y + rect.h / 2, 26, color);
			}
			Line({x + space, rect.y, width, rect.h}, label, 20, color);
		};
		button(no, danger ? "Cancel" : "No", "I_QM_BACK", !choice, INK);
		button(yes, danger ? danger : "Yes", "I_QM_DELETE", choice, danger ? RED : INK);
		Footer("A  Select        B  Back");
		Present();
	}
	return finish(false);
}

// A list in a popup. Opened from a row, it drops down from it.
int Launcher::Choose(UiText rawtitle, const std::vector<std::string> &choices, int initial) {
	if (choices.empty()) {
		return -1;
	}
	const std::string title((std::string_view)rawtitle);
	const bool dropdown = dropdown_ != nullptr;
	const SDL_FRect row = dropdown ? *dropdown_ : SDL_FRect{};
	constexpr float itemHeight = 44, padding = 10, textInset = 18, markSpace = 34;
	constexpr int textSize = 20;
	const int count = (int)choices.size();
	float widest = 0;
	for (const std::string &choice : choices) {
		widest = std::max(widest, TextWidth(choice, textSize));
	}
	SDL_FRect box;
	int visible;
	const float titleHeight = dropdown ? 0 : 52;
	if (dropdown) {
		box.w = std::ceil(std::clamp(widest + (textInset + padding) * 2 + markSpace, 240.f, row.w * .75f));
		box.x = row.x + row.w - box.w;
		const float spaceBelow = FOOTER_TOP - 12 - (row.y + row.h), spaceAbove = row.y - 16;
		const float wanted = std::min(count, 8) * itemHeight + padding * 2;
		const bool below = spaceBelow >= wanted || spaceBelow >= spaceAbove;
		visible = std::clamp((int)(((below ? spaceBelow : spaceAbove) - padding * 2) / itemHeight), 1, std::min(count, 8));
		box.h = visible * itemHeight + padding * 2;
		box.y = below ? row.y + row.h + 4 : row.y - box.h - 4;
	} else {
		visible = std::min(count, 10);
		box.w = std::ceil(std::clamp(widest + (textInset + padding) * 2 + markSpace, 480.f, 900.f));
		box.h = titleHeight + visible * itemHeight + padding * 2;
		box.x = std::round((WIDTH - box.w) / 2);
		box.y = std::round((HEIGHT - box.h) / 2);
	}
	const float listTop = box.y + titleHeight + padding;
	int selection = std::clamp(initial, 0, count - 1), top = std::clamp(selection - visible / 2, 0, count - visible);
	float touchStart = 0;
	int touchTop = 0;
	bool touchMoved = false;
	auto finish = [&](int result) {
		stickNavigation_.Reset();
		repeatDirection_ = 0;
		return result;
	};
	repeatDirection_ = 0;
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				return finish(-1);
			}
			if (Confirm(event)) {
				return finish(selection);
			}
			const int direction = Navigate(event);
			if (std::abs(direction) == 2) {
				selection = (selection + (direction > 0 ? 1 : -1) + count) % count;
				Sound(0);
			}
			if (event.type == SDL_EVENT_MOUSE_WHEEL) {
				selection = std::clamp(selection - (int)event.wheel.y, 0, count - 1);
			}
			if (event.type == SDL_EVENT_FINGER_DOWN) {
				touchStart = event.tfinger.y;
				touchTop = top;
				touchMoved = false;
			}
			if (event.type == SDL_EVENT_FINGER_MOTION && (touchMoved || std::abs(event.tfinger.y - touchStart) > 16)) {
				touchMoved = true;
				top = std::clamp(touchTop - (int)std::round((event.tfinger.y - touchStart) / itemHeight), 0, count - visible);
				selection = std::clamp(selection, top, top + visible - 1);
			}
			if (event.type == SDL_EVENT_MOUSE_BUTTON_UP || (event.type == SDL_EVENT_FINGER_UP && !touchMoved)) {
				const float px = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x;
				const float py = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y;
				if (px < box.x || px >= box.x + box.w || py < listTop || py >= listTop + visible * itemHeight) {
					return finish(-1);
				}
				return finish(top + (int)((py - listTop) / itemHeight));
			}
		}
		top = std::clamp(top, std::max(0, selection - visible + 1), selection);
		if (backdrop_) {
			backdrop_();
		} else {
			Background(PAGE_DIM);
		}
		Fill(0, 0, WIDTH, HEIGHT, {0, 0, 0, (uint8_t)(dropdown ? 100 : 130)});
		Round(box.x - 5, box.y - 1, box.w + 10, box.h + 14, 24, {0, 0, 0, 70});
		Round(box.x, box.y, box.w, box.h, 20, POPUP);
		if (!dropdown) {
			Line({box.x + padding + textInset, box.y + 10, box.w - (padding + textInset) * 2, 46}, title, 24, INK, -1, true, true);
		}
		for (int i = top; i < top + visible; ++i) {
			const SDL_FRect item{box.x + padding, listTop + (i - top) * itemHeight, box.w - padding * 2, itemHeight};
			const bool selected = i == selection;
			if (selected) {
				Round(item.x, item.y, item.w, item.h, 12, INK);
			}
			Line({item.x + textInset, item.y, item.w - textInset * 2 - markSpace, item.h}, choices[i], textSize, selected ? ON_INK : INK, -1, selected);
			if (i == initial) {
				Symbol("I_QM_CHECK", item.x + item.w - 26, item.y + item.h / 2, 26, selected ? ON_INK : ACCENT);
			}
		}
		if (count > visible) {
			const float track = visible * itemHeight, thumb = std::max(24.f, track * visible / count);
			Round(box.x + box.w - 7, listTop + (track - thumb) * top / (count - visible), 4, thumb, 2, ACCENT);
		}
		Footer("A  Select        B  Back");
		Present();
	}
	return finish(-1);
}

// What is being done, on an otherwise empty screen.
void Launcher::Status(std::string_view title, std::string_view detail, float progress, std::string_view extra) {
	Background(PAGE_DIM);
	constexpr float width = 840, inset = 40;
	const float height = 150 + (progress >= 0 ? 46 : 0) + (extra.empty() ? 0 : 34);
	const float x = (WIDTH - width) / 2, y = std::round((HEIGHT - height) / 2);
	Round(x, y, width, height, 22, TILE);
	Line({x + inset, y + 34, width - inset * 2, 40}, title, 27, INK, 0, true, true);
	Line({x + inset, y + 84, width - inset * 2, 32}, detail, 20, SOFT, 0, true);
	float bottom = y + 140;
	if (progress >= 0) {
		Round(x + inset, bottom, width - inset * 2, 12, 6, SWITCH_OFF);
		Round(x + inset, bottom, std::max(12.f, (width - inset * 2) * std::min(progress, 1.f)), 12, 6, ACCENT);
		bottom += 30;
	}
	Line({x + inset, bottom - 4, width - inset * 2, 28}, extra, 18, SOFT, 0);
}

bool Launcher::Busy(UiText rawtitle, const std::function<void(const std::atomic<bool> &)> &work, bool cancelable) {
	const std::string title((std::string_view)rawtitle);
	const Restore busy(busy_, true);
	transferred_ = 0;
	operationProgress_ = -1.f;
	{
		std::lock_guard<std::mutex> lock(progressMutex_);
		progress_.clear();
	}
	std::atomic<bool> done{false}, cancel{false};
	std::thread thread([&] {
		SetCurrentThreadAffinity(ThreadAffinityRole::IO);
		work(cancel);
		done.store(true, std::memory_order_release);
	});
	while (!done.load(std::memory_order_acquire)) {
		if (!Frame()) {
			cancel.store(true, std::memory_order_relaxed);
		}
		SDL_Event event{};
		while (Poll(&event)) {
			if (cancelable && Back(event)) {
				cancel.store(true, std::memory_order_relaxed);
			}
		}
		std::string detail;
		{
			std::lock_guard<std::mutex> lock(progressMutex_);
			detail = progress_;
		}
		Status(title, cancel ? Tr("Cancelling...") : detail.empty() ? Tr("Please wait...") : std::string_view(detail), operationProgress_.load(),
			   transferred_ ? NiceSizeFormat(transferred_.load()) : std::string());
		Footer(cancelable ? "B  Cancel" : "Please wait...");
		Present();
	}
	thread.join();
	repeatDirection_ = 0;
	return !cancel;
}

bool Launcher::Number(UiText rawtitle, float *value, float minimum, float maximum, float step, float defaultValue,
					  const std::function<std::string(float)> &format) {
	if (!(maximum > minimum) || !(step > 0)) {
		return false;
	}
	const std::string title((std::string_view)rawtitle);
	float current = std::clamp(std::isfinite(*value) ? *value : defaultValue, minimum, maximum);
	auto text = [&](float v) { return format ? format(v) : StringFromFormat("%.2f", v); };
	auto adjust = [&](float v) { current = SliderValue(v, minimum, maximum, step); };
	constexpr float width = 800, height = 300, inset = 40;
	const SDL_FRect box{(WIDTH - width) / 2, (HEIGHT - height) / 2, width, height};
	const float trackX = box.x + inset, trackWidth = width - inset * 2, trackY = box.y + 148;
	const float buttonWidth = (trackWidth - 12) / 2;
	const SDL_FRect cancel{trackX, box.y + height - 56 - 26, buttonWidth, 56}, apply{trackX + buttonWidth + 12, cancel.y, buttonWidth, 56};
	bool dragging = false;
	repeatDirection_ = 0;
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				repeatDirection_ = 0;
				return false;
			}
			if (Confirm(event)) {
				*value = current;
				repeatDirection_ = 0;
				return true;
			}
			const int direction = Navigate(event);
			if (direction) {
				adjust(current + (direction > 0 ? 1 : -1) * (std::abs(direction) == 1 ? step : std::max(step, (maximum - minimum) / 20)));
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDLK_PAGEUP)) {
				adjust(current - std::max(step, (maximum - minimum) / 20));
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDLK_PAGEDOWN)) {
				adjust(current + std::max(step, (maximum - minimum) / 20));
			}
			if (Menu(event)) {
				current = std::clamp(defaultValue, minimum, maximum);
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
				std::string input = StringFromFormat("%.2f", current);
				float parsed;
				if (Prompt(title, &input) && TryParse(input, &parsed) && std::isfinite(parsed)) {
					// Finer steps than the slider has
					current = std::clamp(parsed, minimum, maximum);
				}
			}
			const bool down = event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
			const bool motion = event.type == SDL_EVENT_FINGER_MOTION || event.type == SDL_EVENT_MOUSE_MOTION;
			const bool up = event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP;
			if (down || motion || up) {
				const bool finger =
					event.type == SDL_EVENT_FINGER_DOWN || event.type == SDL_EVENT_FINGER_MOTION || event.type == SDL_EVENT_FINGER_UP;
				const SDL_FPoint point{finger ? event.tfinger.x : motion ? event.motion.x : event.button.x,
									   finger ? event.tfinger.y : motion ? event.motion.y : event.button.y};
				if (down) {
					dragging = point.x >= trackX - 30 && point.x <= trackX + trackWidth + 30 && std::abs(point.y - trackY) <= 36;
				}
				if (dragging) {
					adjust(minimum + std::clamp((point.x - trackX) / trackWidth, 0.f, 1.f) * (maximum - minimum));
				} else if (up && SDL_PointInRectFloat(&point, &apply)) {
					*value = current;
					repeatDirection_ = 0;
					return true;
				} else if (up && SDL_PointInRectFloat(&point, &cancel)) {
					repeatDirection_ = 0;
					return false;
				}
				dragging = dragging && !up;
			}
		}
		Popup(width, height);
		const std::string shown = text(current);
		const float shownWidth = std::min(TextWidth(shown, 30) + 2, trackWidth / 2);
		Line({trackX, box.y + 26, trackWidth - shownWidth - 20, 44}, title, 25, INK, -1, true, true);
		Line({trackX + trackWidth - shownWidth, box.y + 26, shownWidth, 44}, shown, 30, ACCENT, 1);
		const float position = (current - minimum) / (maximum - minimum) * trackWidth;
		Line({trackX, trackY - 56, trackWidth, 28}, text(minimum), 17, SOFT);
		Line({trackX, trackY - 56, trackWidth, 28}, text(maximum), 17, SOFT, 1);
		Round(trackX, trackY - 5, trackWidth, 10, 5, SWITCH_OFF);
		Round(trackX, trackY - 5, std::max(10.f, position), 10, 5, ACCENT);
		Round(trackX + position - 15, trackY - 15, 30, 30, 15, INK);
		Round(cancel.x, cancel.y, cancel.w, cancel.h, 14, {255, 255, 255, 16});
		Line(cancel, "Cancel", 20, INK, 0);
		Round(apply.x, apply.y, apply.w, apply.h, 14, INK);
		Line(apply, "Apply", 20, ON_INK, 0);
		Footer("Left / Right  Change        X  Enter value        Y  Reset        A  Apply        B  Cancel");
		Present();
	}
	return false;
}

static Path StorageParent(const Path &path) {
	const std::string &text = path.ToString();
	const size_t colon = text.find(':');
	if (text == "/" || (colon != std::string::npos && text.find_first_not_of('/', colon + 1) == std::string::npos)) {
		return {};
	}
	return path.NavigateUp();
}

// The index of a folder in the library's sources, -1 if it isn't one.
static int GameFolderIndex(const Path &path) {
	const auto sources = SwitchLibrary::GetSources();
	for (size_t i = 0; i < sources.size(); ++i) {
		const std::string source = SwitchLibrary::ResolveSource(sources[i]);
		if (!source.empty() && StableGameIdentity(Path(source)) == StableGameIdentity(path)) {
			return (int)i;
		}
	}
	return -1;
}

static bool IsInstallable(const Path &path) {
	const std::string extension = Lower(path.GetFileExtension());
	return extension == ".zip" || extension == ".7z" || extension == ".pkg";
}

static bool IsPlayable(const Path &path) {
	const std::string extension = Lower(path.GetFileExtension());
	for (const char *playable : {".iso", ".cso", ".chd", ".pbp", ".elf", ".prx", ".ppst", ".ppdmp", ".cue", ".ccd", ".mds", ".bin", ".img"}) {
		if (extension == playable) {
			return true;
		}
	}
	return false;
}

bool Launcher::ConnectShare(const SwitchStorage::SmbShare &share) {
	std::string error;
	bool connected = SwitchStorage::IsSmbMounted(share.id);
	if (!connected && Busy("Connecting to SMB", [&](const auto &cancel) { connected = SwitchStorage::MountSmb(share, &error, &cancel); }) && !connected) {
		Message("Could not connect", Tr(error));
	}
	return connected;
}

Path Launcher::StorageLocation(std::string_view title) {
	while (Frame()) {
		SwitchStorage::InitializeUsb();
		std::vector<SwitchStorage::Location> usb;
		std::vector<SwitchStorage::SmbShare> shares;
		auto refresh = [&] {
			usb = SwitchStorage::ListUsbLocations();
			shares = SwitchLibrary::GetSmbShares();
			return usb.size() + shares.size();
		};
		const size_t locations = refresh();
		bool changed = false;
		RowPage page;
		page.horizontalChanges = false;
		page.hints = SwitchStorage::CanEjectUsb && !usb.empty() ? "A  Open        X  Actions        B  Back" : "A  Open        B  Back";
		// The rows are fixed while the page is open.
		page.close = [&] { return changed; };
		page.input = [&](int selected, const SDL_Event &event) {
			if (!SwitchStorage::CanEjectUsb || !Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X) || selected < 1 || selected > (int)usb.size()) {
				return false;
			}
			const auto location = usb[selected - 1];
			std::string error;
			if (Ask("Safely eject USB?", location.label) && !SwitchStorage::SafelyEjectUsb(location.id, &error)) {
				Message("Could not eject USB", Tr(error));
			}
			return true;
		};
		const int selected = Rows(
			title,
			[&] {
				changed = refresh() != locations;
				std::vector<Row> rows;
				auto add = [&](const char *icon, Row row) {
					row.icon = icon;
					rows.push_back(std::move(row));
				};
				add("I_QM_CARD", {"SD card", ">"});
				for (const auto &location : usb) {
					add("I_QM_USB", {location.label, "USB"});
				}
				for (const auto &share : shares) {
					add("I_QM_NETWORK", {share.name, SwitchStorage::IsSmbMounted(share.id) ? "SMB" : "Disconnected"});
				}
				add("I_QM_SETTINGS", {"SMB network shares", ">"});
				rows.back().group = true;
				return rows;
			},
			-1, page);
		if (changed) {
			continue;
		}
		if (selected < 0) {
			return {};
		}
		if (selected == 0) {
			return Path("/");
		}
		if (selected <= (int)usb.size()) {
			return Path(usb[selected - 1].path);
		}
		if (selected > (int)locations) {
			NetworkShares();
			continue;
		}
		const auto &share = shares[selected - usb.size() - 1];
		if (ConnectShare(share)) {
			return Path(SwitchStorage::SmbBrowsePath(share));
		}
	}
	return {};
}

void Launcher::GameFolders() {
	auto choose = [this](size_t index, const Path &start) {
		const std::string path = Browse(start, true);
		if (!path.empty() && !SwitchLibrary::ReplaceSource(index, Path(path))) {
			Message("Game folder", "This folder is already in the library.");
		}
	};
	RowPage page;
	page.hints = "A  Select        B  Back";
	Rows("Game folders", [&] {
		std::vector<Row> rows{{"Add game folder", "", [choose](int) { choose(SIZE_MAX, Path()); }}};
		rows[0].icon = "I_QM_PLUS";
		const auto folders = SwitchLibrary::GetSources();
		for (size_t i = 0; i < folders.size(); ++i) {
			const std::string name = SwitchLibrary::DescribeSource(folders[i]);
			rows.push_back({name, ">", [this, choose, i, name, folder = folders[i]](int) {
								switch (Choose("Game folder", {std::string(Tr("Change folder")), std::string(Tr("Move Up")),
															   std::string(Tr("Move Down")), std::string(Tr("Remove"))},
											   -1)) {
								case 0:
									choose(i, Path(SwitchLibrary::ResolveSource(folder)));
									break;
								case 1:
									SwitchLibrary::MoveSource(i, -1);
									break;
								case 2:
									SwitchLibrary::MoveSource(i, 1);
									break;
								case 3:
									if (Ask("Remove game folder?", name + "\n\n" + std::string(Tr("Files remain on storage")))) {
										SwitchLibrary::RemoveSource(i);
									}
									break;
								}
							}});
			rows.back().icon = "I_QM_FOLDER";
			rows.back().group = i == 0;
		}
		return rows;
	}, -1, page);
}

void Launcher::NetworkShares() {
	RowPage page;
	page.hints = "A  Select        B  Back";
	Rows("SMB network shares", [&] {
		std::vector<Row> rows{{"Add SMB share", "", [this](int) { EditShare({}); }}};
		rows[0].icon = "I_QM_PLUS";
		for (const auto &share : SwitchLibrary::GetSmbShares()) {
			const bool connected = SwitchStorage::IsSmbMounted(share.id);
			const std::string address = "smb://" + share.server + "/" + share.share + (share.path.empty() ? "" : "/" + share.path);
			rows.push_back({share.name + "  -  " + address,
							connected ? std::string(Tr("Connected")) : std::string(Tr("Disconnected")) + (share.autoMount ? " - auto" : ""),
							[this, share, connected](int) {
								switch (Choose(share.name, {std::string(Tr(connected ? "Disconnect" : "Connect")), std::string(Tr("Edit")),
															std::string(Tr("Connect at startup")) + ": " + std::string(Tr(share.autoMount ? "On" : "Off")),
															std::string(Tr("Remove"))},
											   -1)) {
								case 0:
									if (connected) {
										SwitchStorage::UnmountSmb(share.id);
									} else {
										ConnectShare(share);
									}
									break;
								case 1:
									EditShare(share);
									break;
								case 2: {
									auto changed = share;
									changed.autoMount = !changed.autoMount;
									SwitchLibrary::SaveSmbShare(changed);
									break;
								}
								case 3:
									if (Ask("Remove share?", share.name)) {
										SwitchLibrary::RemoveSmbShare(share.id);
									}
									break;
								}
							}});
			rows.back().icon = "I_QM_NETWORK";
			rows.back().group = rows.size() == 2;
			if (connected) {
				rows.back().valueColor = SdlColor(SwitchUI::GOOD);
			}
		}
		return rows;
	}, -1, page);
}

std::string Launcher::Browse(Path directory, bool folder, bool images, bool manage) {
	const Restore rail(rail_, nullptr);
	while (Frame()) {
		if (directory.empty()) {
			directory = StorageLocation(manage ? "File manager" : "Storage locations");
			if (directory.empty()) {
				return {};
			}
		}
		std::vector<File::FileInfo> files;
		std::vector<Row> rows;
		bool reload = true;
		// The whole SD card would take too long to search for games.
		const bool canAdd = manage && directory.ToString() != "/";
		int parentRow = 0;
		auto build = [&] {
			if (!reload) {
				return rows;
			}
			reload = false;
			files.clear();
			rows.clear();
			files = FolderEntries(directory);
			if (!manage) {
				RemoveDescribedDiscImages(&files);
			}
			files.erase(std::remove_if(files.begin(), files.end(),
									   [&](const auto &file) {
										   if (file.isDirectory || manage) {
											   return false;
										   }
										   const auto ext = Lower(file.fullName.GetFileExtension());
										   return folder || (images ? ext != ".png" && ext != ".jpg" && ext != ".jpeg"
																	: !IsPlayable(file.fullName) && !IsInstallable(file.fullName));
									   }),
						files.end());
			std::stable_sort(files.begin(), files.end(), [](const auto &a, const auto &b) {
				return a.isDirectory != b.isDirectory ? a.isDirectory : Lower(a.name) < Lower(b.name);
			});
			if (folder) {
				rows.push_back({"Use this folder", directory.ToVisualString()});
			}
			if (canAdd) {
				const bool added = GameFolderIndex(directory) >= 0;
				rows.push_back({"Game folder", Toggle{added}, [&](int) {
									ToggleGameFolder(directory);
									reload = true;
								}});
			}
			if (manage) {
				rows.push_back({"Paste", clipboard_.empty() ? "" : clipboard_.GetFilename(),
								[&](int) {
									Paste(directory);
									reload = true;
								},
								{}, !clipboard_.empty()});
			}
			parentRow = (int)rows.size();
			rows.push_back({"Parent folder", ".."});
			for (const auto &file : files) {
				Row row(file.name, file.isDirectory ? ">" : NiceSizeFormat(file.size));
				row.icon = file.isDirectory ? "I_QM_FOLDER" : "I_QM_FILE";
				row.group = (int)rows.size() == parentRow + 1;
				if (manage && !file.isDirectory) {
					row.change = [&, path = file.fullName](int) {
						if (IsInstallable(path) || IsPlayable(path)) {
							LaunchFile(path);
						} else {
							FileActions(path);
						}
						reload = true;
					};
				}
				rows.push_back(std::move(row));
			}
			return rows;
		};
		RowPage page;
		page.horizontalChanges = false;
		page.hints =
			manage ? "A  Open        X  Actions        Y  Paste        +  New folder        B  Parent folder" : "A  Select        B  Parent folder";
		page.input = [&](int selected, const SDL_Event &event) {
			if (manage && Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
				FileActions(selected > parentRow ? files[selected - parentRow - 1].fullName : directory);
				reload = true;
				return true;
			}
			if (manage && Button(event, SDL_GAMEPAD_BUTTON_WEST, SDLK_Y)) {
				Paste(directory);
				reload = true;
				return true;
			}
			if (manage && Button(event, SDL_GAMEPAD_BUTTON_START, SDLK_PLUS)) {
				reload = true;
				std::string name;
				if (Prompt("New folder", &name) && !name.empty() && name != "." && name != ".." &&
					name.find_first_of("/\\:") == std::string::npos && !File::CreateDir(directory / name)) {
					Message("Could not create folder", name);
				}
				return true;
			}
			return false;
		};
		// Return to the same folder entry after going up, and start at the top on first visit.
		const int selected = Rows(directory.ToVisualString(), build, -1, page);
		if (selected < 0 || selected == parentRow) {
			directory = StorageParent(directory);
			continue;
		}
		if (folder && selected == 0) {
			return directory.ToString();
		}
		const auto &file = files[selected - parentRow - 1];
		if (!file.isDirectory) {
			return file.fullName.ToString();
		}
		directory = file.fullName;
	}
	return {};
}

void Launcher::ToggleGameFolder(const Path &directory) {
	const int index = GameFolderIndex(directory);
	if (index < 0) {
		SwitchLibrary::AddSource(directory);
	} else {
		SwitchLibrary::RemoveSource(index);
	}
}

void Launcher::Updates() {
	if (!updateTask_) {
		updateTask_ = std::make_unique<SwitchUpdateTask>();
		updateTask_->StartCheck();
	}
	auto snapshot = updateTask_->Snapshot();
	std::string status;
	const Restore backdrop(backdrop_, std::function<void()>([&] {
		const float progress = snapshot.total ? (float)((double)snapshot.downloaded / snapshot.total) : -1;
		Status(status, snapshot.release.name, progress,
			   snapshot.total ? NiceSizeFormat(snapshot.downloaded) + " / " + NiceSizeFormat(snapshot.total) : std::string());
		PageHeader("Updates");
	}));
	while (Frame()) {
		snapshot = updateTask_->Snapshot();
		if (snapshot.state == SwitchUpdateState::ReadyToInstall) {
			if (updateTask_->ScheduleInstall()) {
				result_.action = Action::Restart;
				return;
			}
			snapshot = updateTask_->Snapshot();
		}
		SDL_Event event{};
		while (Poll(&event)) {
			const bool tapped = event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP;
			if (Back(event) || (tapped && (event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y) < TOP)) {
				if (snapshot.state == SwitchUpdateState::Downloading) {
					updateTask_->Cancel();
				}
				return;
			}
			if (Confirm(event)) {
				if (snapshot.state == SwitchUpdateState::UpdateAvailable) {
					updateTask_->StartDownload();
				} else if (snapshot.state != SwitchUpdateState::Downloading && snapshot.state != SwitchUpdateState::Checking) {
					updateTask_->StartCheck();
				}
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
				Message("Release notes", snapshot.release.notes);
			}
		}
		switch (snapshot.state) {
		case SwitchUpdateState::Checking:
			status = Tr("Checking GitHub for the latest release...");
			break;
		case SwitchUpdateState::UpdateAvailable:
			status = StringFromFormat(Tr("New version available: %s").data(), snapshot.release.tag.c_str());
			break;
		case SwitchUpdateState::UpToDate:
			status = Tr("PPSSPP is up to date");
			break;
		case SwitchUpdateState::Downloading:
			status = StringFromFormat(Tr("Downloading %s").data(), snapshot.release.assetName.c_str());
			break;
		case SwitchUpdateState::Cancelled:
			status = Tr("Update cancelled");
			break;
		case SwitchUpdateState::Error:
			status = Tr(snapshot.error);
			break;
		default:
			status = Tr("Installing update...");
			break;
		}
		backdrop_();
		Footer(snapshot.state == SwitchUpdateState::Downloading		? "X  Release notes        B  Cancel"
			   : snapshot.state == SwitchUpdateState::UpdateAvailable ? "A  Download        X  Release notes        B  Back"
																	  : "A  Check for updates        X  Release notes        B  Back");
		Present();
	}
}

void Launcher::MoveLibraryState(const Path &source, const Path &target) {
	Section *aliases = ini_.GetOrCreateSection("Aliases");
	for (Entry &entry : games_) {
		std::string relative;
		if (!source.ComputePathTo(entry.path, relative)) {
			continue;
		}
		const Path next = relative.empty() ? target : target / relative;
		const std::string oldKey = entry.key, newKey = ArtKey(next);
		if (favorites_.erase(oldKey)) {
			favorites_.insert(newKey);
		}
		for (std::string &key : recentKeys_) {
			if (key == oldKey) {
				key = newKey;
			}
		}
		std::string alias;
		if (aliases->Get(oldKey, &alias)) {
			aliases->Set(newKey, alias);
			aliases->Delete(oldKey);
		}
		for (const char *suffix : {".cover.png", ".background.png"}) {
			Path oldPath(std::string(ART_DIRECTORY) + "/" + oldKey + suffix), newPath(std::string(ART_DIRECTORY) + "/" + newKey + suffix);
			if (File::Exists(oldPath) && !File::Exists(newPath)) {
				File::Rename(oldPath, newPath);
			}
		}
		InvalidateArtwork(entry);
		if (g_recentFiles.ContainsFile(entry.path.ToString())) {
			g_recentFiles.Remove(entry.path.ToString());
			g_recentFiles.Add(next.ToString());
		}
		entry.path = next;
		entry.identity = StableGameIdentity(next);
		entry.key = newKey;
		entry.info = g_gameInfoCache->GetInfo(nullptr, next, GameInfoFlags::PARAM_SFO);
	}
	const auto sources = SwitchLibrary::GetSources();
	for (size_t i = sources.size(); i > 0; --i) {
		const Path resolved(SwitchLibrary::ResolveSource(sources[i - 1]));
		std::string relative;
		if (source.ComputePathTo(resolved, relative)) {
			SwitchLibrary::RemoveSource(i - 1);
			SwitchLibrary::AddSource(relative.empty() ? target : target / relative);
		}
	}
	Save();
}

static std::string LanguageName(const std::string &code) {
	const auto &names = GetLangValuesMapping();
	const auto found = names.find(code);
	return found == names.end() ? code : found->second.first;
}

void Launcher::ChangeLanguage() {
	std::vector<File::FileInfo> files;
	g_VFS.GetFileListing("lang", &files, "ini");
	std::vector<std::string> languages;
	std::vector<Row> rows;
	int current = 0;
	for (const auto &file : files) {
		const std::string code = file.name.substr(0, file.name.find('.'));
		const bool selected = code == g_Config.sLanguageIni;
		if (selected) {
			current = (int)languages.size();
		}
		languages.push_back(code);
		rows.push_back({LanguageName(code), selected ? "Selected" : ""});
	}
	const int choice = Rows("PPSSPP language", [&] { return rows; }, current);
	if (choice >= 0 && g_i18nrepo.LoadIni(languages[choice])) {
		g_Config.sLanguageIni = languages[choice];
		LoadFonts();
	}
}

void Launcher::Shaders() {
	ReloadAllPostShaderInfo(nullptr);
	auto shaderLabel = [](const std::string &section) {
		for (const auto &shader : GetAllPostShaderInfo()) {
			if (shader.section == section) {
				return std::string(g_i18nrepo.T(I18NCat::POSTSHADERS, shader.section, shader.name));
			}
		}
		return section;
	};
	auto textureShaderLabel = [](const std::string &section) {
		for (const auto &shader : GetAllTextureShaderInfo()) {
			if (shader.section == section) {
				return std::string(g_i18nrepo.T(I18NCat::TEXTURESHADERS, shader.section, shader.name));
			}
		}
		return std::string(Tr(section));
	};
	Rows("Post-processing and texture shaders", [&] {
		std::vector<Row> rows;
		for (const std::string &name : g_Config.vPostShaderNames) {
			rows.push_back(
				{shaderLabel(name), ">", [&, name](int) {
					 Rows(shaderLabel(name), [&] {
						 std::vector<Row> options;
						 for (const auto *shader : GetPostShaderChain(name)) {
							 for (int i = 0; i < 4; ++i) {
								 const auto setting = shader->settings[i];
								 if (setting.name.empty()) {
									 continue;
								 }
								 const std::string key = StringFromFormat("%sSettingCurrentValue%d", shader->section.c_str(), i + 1);
								 if (!g_Config.mPostShaderSetting.count(key)) {
									 g_Config.mPostShaderSetting[key] = setting.value;
								 }
								 options.push_back({g_i18nrepo.T(I18NCat::POSTSHADERS, setting.name), Stepped(StringFromFormat("%.2f", g_Config.mPostShaderSetting[key])),
													[this, key, setting](int d) {
														float &value = g_Config.mPostShaderSetting[key];
														if (!d) {
															Number(setting.name, &value, setting.minValue, setting.maxValue,
																   std::max(.001f, setting.step), setting.value);
														} else {
															value =
																std::clamp(value + d * setting.step, setting.minValue, setting.maxValue);
														}
													},
													[key, setting] { g_Config.mPostShaderSetting[key] = setting.value; }});
							 }
						 }
						 auto move = [name](int distance) {
							 auto &names = g_Config.vPostShaderNames;
							 const auto it = std::find(names.begin(), names.end(), name);
							 if (it != names.end() && it - names.begin() + distance >= 0 && names.end() - it > distance) {
								 std::swap(*it, *(it + distance));
							 }
							 FixPostShaderOrder(&names);
						 };
						 options.push_back({"Move earlier", "", [move](int) { move(-1); }});
						 options.push_back({"Move later", "", [move](int) { move(1); }});
						 options.push_back({"Remove", "", [&, name](int) {
												const auto it =
													std::find(g_Config.vPostShaderNames.begin(), g_Config.vPostShaderNames.end(), name);
												if (it != g_Config.vPostShaderNames.end()) {
													g_Config.vPostShaderNames.erase(it);
												}
												FixPostShaderOrder(&g_Config.vPostShaderNames);
											}});
						 return options;
					 });
				 }});
		}
		rows.push_back({"Add postprocessing shader", "+", [&](int) {
							std::vector<Row> choices;
							std::vector<std::string> names;
							for (const auto &shader : GetAllPostShaderInfo()) {
								if (!shader.visible || shader.isStereo || shader.section == "Off" ||
									std::find(g_Config.vPostShaderNames.begin(), g_Config.vPostShaderNames.end(), shader.section) !=
										g_Config.vPostShaderNames.end()) {
									continue;
								}
								names.push_back(shader.section);
								choices.push_back({shaderLabel(shader.section), ""});
							}
							const int selected = Rows("Postprocessing shaders", [&] { return choices; });
							if (selected >= 0) {
								g_Config.vPostShaderNames.push_back(names[selected]);
								FixPostShaderOrder(&g_Config.vPostShaderNames);
							}
						}});
		rows.push_back({"Texture scaling shader", textureShaderLabel(g_Config.sTextureShaderName), [&](int) {
							std::vector<std::string> choices{std::string(Tr("Off"))};
							std::vector<std::string> names{"Off"};
							for (const auto &shader : GetAllTextureShaderInfo()) {
								if (shader.hidden || shader.section == "Off") {
									continue;
								}
								names.push_back(shader.section);
								choices.push_back(textureShaderLabel(shader.section));
							}
							const int current = (int)(std::find(names.begin(), names.end(), g_Config.sTextureShaderName) - names.begin());
							const int selected = Choose("Texture scaling shader", choices, current < (int)names.size() ? current : 0);
							if (selected >= 0) {
								g_Config.sTextureShaderName = names[selected];
								g_Config.bTexHardwareScaling = names[selected] != "Off";
							}
						}});
		rows.push_back({"Clear post-processing shaders", ">", [&](int) { g_Config.vPostShaderNames.clear(); }});
		g_Config.bShaderChainRequires60FPS = PostShaderChainRequires60FPS(GetFullPostShadersChain(g_Config.vPostShaderNames));
		return rows;
	});
}

void Launcher::DisplayLayoutSettings() {
	DisplayLayoutConfig &layout = g_Config.displayLayoutLandscape;
	ReloadAllOverlayInfo();
	static const char *const rotationNames[] = {"Landscape", "Portrait", "Landscape Reversed", "Portrait Reversed"};
	static constexpr int rotationValues[] = {
		ROTATION_LOCKED_HORIZONTAL,
		ROTATION_LOCKED_VERTICAL,
		ROTATION_LOCKED_HORIZONTAL180,
		ROTATION_LOCKED_VERTICAL180,
	};
	auto rotationIndex = [&] {
		for (int i = 0; i < 4; ++i) {
			if (layout.iInternalScreenRotation == rotationValues[i]) {
				return i;
			}
		}
		return 0;
	};
	Rows("Display layout & overlays", [&] {
		const auto overlays = GetAllOverlayInfo();
		std::string overlayName = std::string(Tr("Off"));
		if (!layout.sOverlay.empty()) {
			overlayName = layout.sOverlay;
			for (const auto &info : overlays) {
				if (info.id == layout.sOverlay) {
					overlayName = info.name;
					break;
				}
			}
		}
		std::vector<Row> rows{
			{"Overlay (bezel)", overlayName,
			 [&](int) {
				 ReloadAllOverlayInfo();
				 const auto current = GetAllOverlayInfo();
				 std::vector<std::string> choices{std::string(Tr("Off")), std::string(Tr("Load overlay image..."))};
				 int initial = layout.sOverlay.empty() ? 0 : -1;
				 for (size_t i = 0; i < current.size(); ++i) {
					 if (current[i].id == layout.sOverlay) {
						 initial = (int)i + 2;
					 }
					 choices.push_back(current[i].name);
				 }
				 const int selected = Choose("Overlay (bezel)", choices, initial);
				 if (selected == 0) {
					 layout.sOverlay.clear();
				 } else if (selected == 1) {
					 const std::string path = Browse(Path(), false, true);
					 if (!path.empty()) {
						 std::string id;
						 if (ImportOverlayImage(Path(path), &id)) {
							 layout.sOverlay = id;
						 } else {
							 Message("Overlay import failed", "Choose a valid PNG image.");
						 }
					 }
				 } else if (selected >= 2) {
					 layout.sOverlay = current[selected - 2].id;
				 }
			 },
			 [&] { layout.sOverlay.clear(); }},
			{"Screen Scaling Filter", Stepped(layout.iDisplayFilter == SCALE_NEAREST ? "Nearest" : "Linear"),
			 [&](int) { layout.iDisplayFilter = layout.iDisplayFilter == SCALE_NEAREST ? SCALE_LINEAR : SCALE_NEAREST; },
			 ResetTo(&layout.iDisplayFilter, SCALE_LINEAR)},
			{"Stretch", Toggle{layout.bDisplayStretch},
			 [&](int) { layout.bDisplayStretch = !layout.bDisplayStretch; },
			 ResetTo(&layout.bDisplayStretch, false)},
			{"Integer scale factor", Toggle{layout.bDisplayIntegerScale},
			 [&](int) { layout.bDisplayIntegerScale = !layout.bDisplayIntegerScale; },
			 ResetTo(&layout.bDisplayIntegerScale, false)},
			{"Display scale", Stepped(StringFromFormat("%.0f%%", layout.fDisplayScale * 100.f)),
			 [&](int d) {
				 if (d == 0) {
					 Number("Display scale", &layout.fDisplayScale, 0.20f, 2.00f, 0.05f, 1.0f,
							[](float v) { return StringFromFormat("%.0f%%", v * 100.f); });
				 } else {
					 layout.fDisplayScale = std::clamp(layout.fDisplayScale + d * 0.05f, 0.20f, 2.00f);
				 }
			 },
			 ResetTo(&layout.fDisplayScale, 1.0f)},
			{"Aspect Ratio", Stepped(StringFromFormat("%.2f", layout.fDisplayAspectRatio)),
			 [&](int d) {
				 if (d == 0) {
					 Number("Aspect Ratio", &layout.fDisplayAspectRatio, 0.50f, 2.00f, 0.05f, 1.0f);
				 } else {
					 layout.fDisplayAspectRatio = std::clamp(layout.fDisplayAspectRatio + d * 0.05f, 0.50f, 2.00f);
				 }
			 },
			 ResetTo(&layout.fDisplayAspectRatio, 1.0f)},
			{"Rotation", Stepped(rotationNames[rotationIndex()]),
			 [&](int d) {
				 if (d == 0) {
					 std::vector<std::string> choices;
					 for (const char *name : rotationNames) {
						 choices.emplace_back(Tr(name));
					 }
					 const int picked = Choose("Rotation", choices, rotationIndex());
					 if (picked >= 0) {
						 layout.iInternalScreenRotation = rotationValues[picked];
					 }
				 } else {
					 layout.iInternalScreenRotation = rotationValues[(rotationIndex() + (d < 0 ? 3 : 1)) % 4];
				 }
			 },
			 ResetTo(&layout.iInternalScreenRotation, ROTATION_LOCKED_HORIZONTAL)},
		};
		if (layout.iInternalScreenRotation != ROTATION_LOCKED_HORIZONTAL) {
			rows.push_back({"Rotate controls", Toggle{layout.bRotateControlsWithScreen},
							[&](int) { layout.bRotateControlsWithScreen = !layout.bRotateControlsWithScreen; },
							ResetTo(&layout.bRotateControlsWithScreen, true)});
		}
		rows.push_back({"Reset display layout", ">", [&](int) {
							if (Ask("Reset display layout?", "The overlay is kept. Scale, position, aspect ratio and rotation are reset.")) {
								const std::string overlay = layout.sOverlay;
								layout.ResetToDefault("DisplayLayout.Landscape");
								layout.sOverlay = overlay;
							}
						}});
		return rows;
	});
}

void Launcher::FrameGeneration(Entry *entry) {
	const bool hasFp16 = SwitchLSFG_DllHasFp16();
	Rows("Frame Generation", [&] {
		static const char *const flowNames[] = {"Quarter resolution", "Half resolution", "Full resolution"};
		static constexpr float flowScales[] = {0.25f, 0.5f, 1.0f};
		static constexpr auto FlowIndex = [] {
			return g_Config.fSwitchFrameGenerationFlowScale >= 1.0f ? 2 : g_Config.fSwitchFrameGenerationFlowScale >= 0.5f ? 1 : 0;
		};
		static const char *const modeNames[] = {"Fixed", "Adaptive"};
		const int modeIndex = g_Config.iSwitchFrameGenerationMode == 0 ? 0 : 1;
		const bool fixedMode = modeIndex == 0;
		const int mult = std::clamp(g_Config.iSwitchFrameGenerationMultiplier, 2, 4);
#if defined(__SWITCH2__)
		static const char *const targetNames[] = {"Auto", "50 FPS", "60 FPS", "90 FPS", "120 FPS"};
		static constexpr int targetValues[] = {0, 50, 60, 90, 120};
#else
		static const char *const targetNames[] = {"Auto", "50 FPS", "60 FPS"};
		static constexpr int targetValues[] = {0, 50, 60};
#endif
		int targetIndex = 0;
		for (int i = 0; i < (int)std::size(targetValues); ++i) {
			if (g_Config.iSwitchFrameGenerationTargetFps == targetValues[i]) {
				targetIndex = i;
				break;
			}
		}
		const bool installed = SwitchLSFG_DllInstalled();
		const bool fgOn = g_Config.bSwitchFrameGeneration;
		const int sharpness = std::clamp(g_Config.iSwitchMakoScalerSharpness, 0, 100);

		std::vector<Row> rows;
		rows.push_back(
			{"LSFG", Toggle{fgOn},
			 [&](int) {
				 if (!g_Config.bSwitchFrameGeneration && !SwitchLSFG_DllInstalled()) {
					 Message("LSFG is not ready",
							 "Copy your compatible Lossless.dll to sdmc:/config/lsfg/ before enabling frame generation.");
					 return;
				 }
				 g_Config.bSwitchFrameGeneration = !g_Config.bSwitchFrameGeneration;
				 if (g_Config.bSwitchFrameGeneration && g_Config.iGPUBackend != (int)GPUBackend::DEKO3D) {
					 g_Config.iGPUBackend = (int)GPUBackend::VULKAN;
				 }
			 },
			 ResetTo(&g_Config.bSwitchFrameGeneration, false)});

		Row dllRow{"Lossless.dll", installed ? "Installed" : "Not installed",
			 [this](int) {
				 Message("Lossless Scaling", "Adds frames in between: 2x to 4x, or up to a target frame rate.\nPlace your compatible "
											 "Lossless.dll in sdmc:/config/lsfg/.\nThe library is supplied separately.");
			 }};
		dllRow.valueColor = SdlColor(SwitchUI::StatusColor(installed));
		rows.push_back(std::move(dllRow));

		rows.push_back(
			{"Model", Stepped(g_Config.iSwitchFrameGenerationModel == 1 ? "LSFG 4" : "LSFG 3.1"),
			 [](int) { g_Config.iSwitchFrameGenerationModel = g_Config.iSwitchFrameGenerationModel == 1 ? 0 : 1; },
			 ResetTo(&g_Config.iSwitchFrameGenerationModel, 0), fgOn,
			 std::string(Tr("LSFG 4 needs the Lossless.dll of Lossless Scaling 3.3 or later. With an older one, LSFG 3.1 runs."))});

		rows.push_back(
			{"Mode", Stepped(modeNames[modeIndex]),
			 [](int) { g_Config.iSwitchFrameGenerationMode = g_Config.iSwitchFrameGenerationMode == 0 ? 1 : 0; },
			 ResetTo(&g_Config.iSwitchFrameGenerationMode, 1), fgOn});

		if (fixedMode) {
			rows.push_back(
				{"Multiplier", Stepped(StringFromFormat("%dx", mult)),
				 [](int d) {
					 const int cur = std::clamp(g_Config.iSwitchFrameGenerationMultiplier, 2, 4);
					 const int step = d < 0 ? -1 : 1;
					 g_Config.iSwitchFrameGenerationMultiplier = 2 + ((cur - 2 + step + 3) % 3);
				 },
				 ResetTo(&g_Config.iSwitchFrameGenerationMultiplier, 2), fgOn});
		} else {
			rows.push_back(
				{"Adaptive target", Stepped(targetNames[targetIndex]),
				 [](int d) {
					 const int n = (int)std::size(targetValues);
					 int cur = 0;
					 for (int i = 0; i < n; ++i) {
						 if (g_Config.iSwitchFrameGenerationTargetFps == targetValues[i]) {
							 cur = i;
							 break;
						 }
					 }
					 const int step = d < 0 ? -1 : 1;
					 g_Config.iSwitchFrameGenerationTargetFps = targetValues[(cur + step + n) % n];
				 },
				 ResetTo(&g_Config.iSwitchFrameGenerationTargetFps, 0), fgOn});
		}

		rows.push_back(
			{"Flow resolution", Stepped(flowNames[FlowIndex()]),
			 [](int d) { g_Config.fSwitchFrameGenerationFlowScale = flowScales[(FlowIndex() + (d < 0 ? 2 : 1)) % 3]; },
			 ResetTo(&g_Config.fSwitchFrameGenerationFlowScale, SWITCH_LSFG_DEFAULT_FLOW_SCALE), fgOn});
		// LSFG 4 has no lighter shaders. A Lossless.dll that has FP16 is older and runs LSFG 3.1.
		if (g_Config.iSwitchFrameGenerationModel != 1 || hasFp16) {
			rows.push_back(
				{"Performance mode", Toggle{g_Config.bSwitchFrameGenerationPerformance},
				 [](int) { g_Config.bSwitchFrameGenerationPerformance = !g_Config.bSwitchFrameGenerationPerformance; },
				 ResetTo(&g_Config.bSwitchFrameGenerationPerformance, true), fgOn});
		}
#if defined(__SWITCH2__)
		if (hasFp16) {
			rows.push_back(
				{"Half-precision (FP16)", Toggle{g_Config.bSwitchFrameGenerationFp16},
				 [](int) { g_Config.bSwitchFrameGenerationFp16 = !g_Config.bSwitchFrameGenerationFp16; },
				 ResetTo(&g_Config.bSwitchFrameGenerationFp16, false), fgOn,
				 std::string(Tr("Requests FP16 compute shaders on Switch 2 (Vulkan shaderFloat16 and Drako3D). "
								"Falls back automatically to FP32 if unsupported."))});
		}
		rows.push_back(
			{"120 Hz Docked Mode", Toggle{g_Config.bSwitchFrameGeneration120Hz},
			 [](int) { g_Config.bSwitchFrameGeneration120Hz = !g_Config.bSwitchFrameGeneration120Hz; },
			 ResetTo(&g_Config.bSwitchFrameGeneration120Hz, false), fgOn,
			 std::string(Tr("Docked, with the Drako3D renderer: frame generation switches the TV to 1440p or 1080p at 120 Hz "
							"for 50/60 FPS games, which LSFG then doubles to 120 FPS. Off, the TV keeps its resolution (up to "
							"4K at 60 Hz) and LSFG doubles 30 FPS games only."))});
#endif

		Row scalerRow{"MAKO Scaler", Toggle{g_Config.bSwitchMakoScaler},
			 [](int) { g_Config.bSwitchMakoScaler = !g_Config.bSwitchMakoScaler; },
			 ResetTo(&g_Config.bSwitchMakoScaler, false), true,
			 std::string(Tr("Open sharpened cubic spatial upscaler with anti-ringing (GPL-3.0-or-later). "
							"Works on Vulkan and native Deko3D/Drako3D without Lossless.dll."))};
		scalerRow.group = true;
		rows.push_back(std::move(scalerRow));

		rows.push_back(
			{"MAKO Scaler sharpness", Stepped(StringFromFormat("%d%%", sharpness)),
			 [this](int d) {
				 const int cur = std::clamp(g_Config.iSwitchMakoScalerSharpness, 0, 100);
				 if (d == 0) {
					 float next = (float)cur;
					 if (Number("MAKO Scaler sharpness", &next, 0.f, 100.f, 5.f, 50.f,
								[](float v) { return StringFromFormat("%.0f%%", v); })) {
						 g_Config.iSwitchMakoScalerSharpness = (int)std::round(next);
					 }
				 } else {
					 g_Config.iSwitchMakoScalerSharpness = std::clamp(cur + d * 5, 0, 100);
				 }
			 },
			 ResetTo(&g_Config.iSwitchMakoScalerSharpness, 50), g_Config.bSwitchMakoScaler});

		rows.push_back(
			{"MAKO SMAA", Toggle{g_Config.bSwitchMakoSMAA},
			 [](int) { g_Config.bSwitchMakoSMAA = !g_Config.bSwitchMakoSMAA; },
			 ResetTo(&g_Config.bSwitchMakoSMAA, false), true,
			 std::string(Tr("Open SMAA 1x (HIGH) post-process anti-aliasing (MIT). "
							"Works on Vulkan and native Deko3D/Drako3D without Lossless.dll."))});
		return rows;
	});
	if (entry && g_Config.bSwitchFrameGeneration && g_Config.iGPUBackend != (int)GPUBackend::DEKO3D) {
		// The graphics backend is global even when LSFG quality is per-game.
		g_Config.iGPUBackend = (int)GPUBackend::VULKAN;
	}
}

void Launcher::Appearance() {
	auto gridSize = [&](const char *label, int *value, int minimum, int maximum, int direction) {
		if (direction) {
			*value = std::clamp(*value + direction, minimum, maximum);
			return;
		}
		std::vector<std::string> choices;
		for (int i = minimum; i <= maximum; ++i) {
			choices.push_back(StringFromInt(i));
		}
		const int selected = Choose(label, choices, *value - minimum);
		if (selected >= 0) {
			*value = minimum + selected;
		}
	};
	Rows("Launcher",
		 [&] {
			 std::vector<Row> rows{
				 {"Language", LanguageName(g_Config.sLanguageIni), [&](int) { ChangeLanguage(); }},
				 {"Theme", Stepped(THEME_NAMES[(int)theme_]),
				  [&](int d) {
					  constexpr int count = (int)std::size(THEME_NAMES);
					  int next = ((int)theme_ + d + count) % count;
					  if (!d) {
						  std::vector<std::string> choices;
						  for (const char *name : THEME_NAMES) {
							  choices.emplace_back(Tr(name));
						  }
						  next = Choose("Theme", choices, (int)theme_);
					  }
					  if (next >= 0) {
						  theme_ = (Theme)next;
					  }
				  }},
				 {"Start page", Stepped(START_PAGE_NAMES[startPage_]),
				  [&](int d) {
					  constexpr int count = (int)std::size(START_PAGE_NAMES);
					  int next = (startPage_ + d + count) % count;
					  if (!d) {
						  std::vector<std::string> choices;
						  for (const char *name : START_PAGE_NAMES) {
							  choices.emplace_back(Tr(name));
						  }
						  next = Choose("Start page", choices, startPage_);
					  }
					  if (next >= 0) {
						  startPage_ = next;
					  }
				  }},
				 {"Grid columns", Stepped(StringFromInt(columns_)), [&](int d) { gridSize("Grid columns", &columns_, 2, 6, d); }},
				 {"Grid rows", Stepped(StringFromInt(rows_)), [&](int d) { gridSize("Grid rows", &rows_, 1, 4, d); }},
				 {"Show game titles", Toggle{titles_}, [&](int) { titles_ = !titles_; }},
				 {"Show region flags", Toggle{showRegions_}, [&](int) { showRegions_ = !showRegions_; }},
				 {"Custom settings badges", Toggle{badges_}, [&](int) { badges_ = !badges_; }},
				 {"Animations", Toggle{animations_}, [&](int) { animations_ = !animations_; }},
				 {"Game preview music", Toggle{playGamePreview_}, [&](int) { playGamePreview_ = !playGamePreview_; }},
				 {"Check updates at boot", Toggle{updateAtBoot_}, [&](int) { updateAtBoot_ = !updateAtBoot_; }},
			 };
			 rows[5].group = true;
#if defined(__SWITCH2__)
			 rows.push_back({"Joy-Con mouse", Toggle{joyConMouseEnabled_},
							 [&](int) {
								 joyConMouseEnabled_ = !joyConMouseEnabled_;
								 if (joyConMouseEnabled_) {
									 joyConMouse_.Start(SDL_GetWindowID(window_));
								 } else {
									 joyConMouse_.Stop();
								 }
							 },
							 {}, true,
							 std::string(Tr("Lets a Joy-Con set down on a surface move a cursor in the launcher (Switch 2). Turn it "
											"off to keep the Joy-Con's shoulder buttons for the launcher only."))});
#endif
			 rows.push_back({"SteamGridDB API key", g_Config.sSteamGridDBAPIKey.empty() ? "Not set" : "Configured",
							 [&](int) { Prompt("SteamGridDB API key", &g_Config.sSteamGridDBAPIKey, true); }});
			 rows.push_back({"Check for updates",
							 updateAvailable_ ? std::string(Tr("Update available"))
											  : std::string(Tr("Installed")) + " " + PPSSPP_SWITCH_RELEASE_VERSION,
							 [&](int) { Updates(); }});
			 rows.back().button = true;
			 return rows;
		 });
}

void Launcher::LibrarySettings() {
	Rows("Library & storage", [&] {
		std::vector<Row> rows;
		auto add = [&](const char *icon, UiText label, const std::string &value, std::function<void(int)> open) {
			rows.push_back({label, value, std::move(open)});
			rows.back().icon = icon;
			rows.back().opens = true;
		};
		const auto shares = SwitchLibrary::GetSmbShares();
		const auto connected = std::count_if(shares.begin(), shares.end(), [](const auto &share) { return SwitchStorage::IsSmbMounted(share.id); });
		add("I_QM_FOLDER", "Game folders", std::to_string(SwitchLibrary::GetSources().size()), [&](int) { GameFolders(); });
		add("I_QM_FILE", "File manager", "SD / USB / SMB", [&](int) { FileManager(Path()); });
		add("I_QM_NETWORK", "SMB network shares", StringFromFormat("%d / %d", (int)connected, (int)shares.size()), [&](int) { NetworkShares(); });
		add("I_QM_SAVE", "Savedata manager", "", [&](int) { Savedata(); });
		add("I_QM_PSP", "Installed PSP games", "", [&](int) { FileManager(GetSysDirectory(DIRECTORY_GAME)); });
		add("I_QM_DOWNLOAD", "Download missing covers", "SteamGridDB", [&](int) { BatchCovers(); });
		return rows;
	});
}

void Launcher::ConfigSettings(std::string_view section, Entry *entry) {
	// Pages other than the first of a category are named after it.
	std::string_view configSection = section;
	for (const std::string_view category : {"CPU", "Graphics", "Sound", "SystemParam", "Network"}) {
		if (startsWith(section, category)) {
			configSection = category;
		}
	}
	if (section == "Textures" || section == "Performance" || section == "Speed") {
		configSection = "Graphics";
	}
	struct Item {
		std::string_view page;
		ConfigSettingRef setting{};
		bool group = false;
	};
	std::vector<Item> items;
	bool group = false;
	const auto all = Config::GetSettings();
	for (const auto key : LauncherSettingKeys(section)) {
		if (key == "-") {
			group = true;
			continue;
		}
		if (key[0] == '>') {
			items.push_back({key.substr(1), {}, std::exchange(group, false)});
			continue;
		}
		const ConfigSettingRef *found = nullptr;
		for (const auto &ref : all) {
			if (ref.setting->IniKey() == key && (ref.section == configSection || !found)) {
				found = &ref;
			}
		}
		if (found) {
			items.push_back({{}, *found, std::exchange(group, false)});
		}
	}
	auto openPage = [this, entry](std::string_view page) {
		if (page == "DisplayLayout") {
			DisplayLayoutSettings();
		} else if (page == "Shaders") {
			Shaders();
		} else if (page == "Firmware") {
			FirmwareSettings();
		} else if (page == "RemoteDiscs") {
			RemoteDiscs();
		} else {
			ConfigSettings(page, entry);
		}
	};
	auto confirmPSPModel = [this](int previous) {
		if (g_Config.iPSPModel == previous) {
			return;
		}
		InstalledFirmwareInfo fw;
		ReadInstalledFirmwareInfo(GetSysDirectory(DIRECTORY_NAND), &fw, false);
		if (InstalledFirmwareFitsModel(fw, g_Config.iPSPModel)) {
			return;
		}
		const std::string detail = ApplySafeSubstitutions(Tr("FirmwareOtherModel"), fw.version);
		if (!Ask("Keep new PSP model?", detail)) {
			g_Config.iPSPModel = previous;
		}
	};
	const bool advanced = endsWith(section, "Advanced");
	Rows(advanced ? SectionLabel(configSection) + " - " + std::string(Tr("Advanced")) : SectionLabel(section), [&] {
		std::vector<Row> rows;
		for (const Item &item : items) {
			if (!item.page.empty()) {
				// These are shared by all games.
				if (!entry || (item.page != "Firmware" && item.page != "RemoteDiscs")) {
					rows.push_back({endsWith(item.page, "Advanced") ? std::string(Tr("Advanced")) : SectionLabel(item.page), ">",
									[openPage, page = item.page](int) { openPage(page); }});
					rows.back().group = item.group;
				}
				continue;
			}
			const ConfigSettingRef &ref = item.setting;
			const ConfigSetting *setting = ref.setting;
			const auto &info = setting->Info();
			const auto key = setting->IniKey();
			if ((key == "MultiSampleLevel" || key == "LowLatencyPresent" || key == "InflightFrames") &&
				g_Config.iGPUBackend != (int)GPUBackend::VULKAN) {
				continue;
			}
			if (g_Config.IsGameSpecific() && !setting->PerGame()) {
				continue;
			}
			void *ptr = const_cast<void *>(setting->GetVoidPtr(ref.block));
			Row row;
			row.group = item.group;
			row.label = SettingLabel(setting);
			if (key == "proAdhocServer") {
				row.label = Tr("Ad hoc server address");
			}
			if (key == "NickName") {
				row.label = Tr("Nickname");
			}
			if (key == "PrimaryDNSServer") {
				row.label = Tr("DNS server");
			}
			if (key == "InfrastructureUsername") {
				row.label = Tr("Infrastructure username");
			}
			row.description = row.label + std::string(Tr(g_Config.IsGameSpecific() ? "\n\nApplies to this game."
																				   : "\n\nApplies to games using the global settings."));
			if (info.HasRange()) {
				row.description += StringFromFormat(Tr("\nRange: %.2f to %.2f").data(), info.minValue, info.maxValue);
			}
			// Reset is only offered when it would change something.
			auto setDefault = [&row](const std::string &value, bool current) {
				row.description += ReplaceAll(std::string(Tr("\nDefault: %s")), "%s", value);
				if (current) {
					row.reset = nullptr;
				}
			};
			row.reset = [this, ptr, info, confirmPSPModel] {
				const int previousModel = g_Config.iPSPModel;
				Config::RestoreSettingToDefault(ptr);
				if (info.onChanged) {
					info.onChanged();
				}
				if (ptr == &g_Config.iGPUBackend) {
					SelectGraphicsBackend(g_Config.iGPUBackend);
				} else if (ptr == &g_Config.iPSPModel) {
					confirmPSPModel(previousModel);
				} else if (ptr == &g_Config.iUISoundStyle) {
					g_BackgroundAudio.SFX().ReloadSamples();
				}
			};
			if (key == "proAdhocServer") {
				AdhocServerListEntry serverEntry;
				if (!AdhocServerNameIsCustom() && !g_Config.sProAdhocServer.empty() &&
					AdhocGetServerByHost(g_Config.sProAdhocServer, &serverEntry)) {
					row.value = serverEntry.name;
				} else {
					row.value = g_Config.sProAdhocServer;
				}
				row.change = [this](int) { AdhocServerSettings(); };
			} else if (setting->type_ == ConfigSetting::Type::TYPE_BOOL) {
				row.toggle = Toggle{*(bool *)ptr};
				row.value = Tr(row.toggle->on ? "On" : "Off");
				setDefault(std::string(Tr(setting->GetDefaultBool() ? "On" : "Off")), *(bool *)ptr == setting->GetDefaultBool());
				row.change = [this, ptr, info](int) {
					*(bool *)ptr = !*(bool *)ptr;
					if (info.onChanged) {
						info.onChanged();
					}
					if (ptr == &g_Config.bUISound && g_Config.bUISound) {
						Sound(1);
					}
				};
			} else if (setting->type_ == ConfigSetting::Type::TYPE_INT && (info.HasChoices() || info.HasRange())) {
				int value = *(int *)ptr;
				auto format = [info](float v) {
					const int value = (int)std::round(v);
					if (info.HasChoices() && value >= info.choiceMin && value < info.choiceMin + info.choiceCount) {
						return std::string(PlainTranslation(g_i18nrepo.T(info.cat, info.choices[value - info.choiceMin])));
					}
					if (value == 0 && info.zeroLabel) {
						return std::string(g_i18nrepo.T(info.cat, info.zeroLabel));
					}
					if (value < 0 && info.negativeLabel) {
						return std::string(g_i18nrepo.T(info.cat, info.negativeLabel));
					}
					return StringFromInt(value) + (info.units ? " " + std::string(g_i18nrepo.T(info.cat, info.units)) : "");
				};
				row.value = format(value);
				// These two save or ask after each change.
				row.stepped = ptr != &g_Config.iGPUBackend && ptr != &g_Config.iPSPModel;
				setDefault(format(setting->GetDefaultInt()), value == setting->GetDefaultInt());
				row.change = [this, ptr, info, setting, format, confirmPSPModel, label = row.label](int d) {
					int &value = *(int *)ptr;
					const int previousModel = g_Config.iPSPModel;
					if (d == 0 && info.HasRange() && !info.HasChoices()) {
						float next = value;
						if (!Number(label, &next, info.negativeLabel ? -1 : info.minValue, info.maxValue, std::max(1.f, info.step),
									setting->GetDefaultInt(), format)) {
							return;
						}
						value = (int)std::round(next);
					} else if (d == 0 && info.HasChoices()) {
						std::vector<std::string> choices;
						std::vector<int> values;
						int current = 0;
						for (int i = 0; i < info.choiceCount; ++i) {
							const int candidate = info.choiceMin + i;
							if (ptr == &g_Config.iGPUBackend && !g_Config.IsBackendEnabled((GPUBackend)candidate)) {
								continue;
							}
							if (candidate == value) {
								current = (int)choices.size();
							}
							values.push_back(candidate);
							choices.emplace_back(PlainTranslation(g_i18nrepo.T(info.cat, info.choices[i])));
						}
						if (ptr == &g_Config.iGPUBackend) {
							auto first = std::find(values.begin(), values.end(), (int)GPUBackend::DEKO3D);
							if (first != values.end()) {
								const auto offset = first - values.begin();
								std::rotate(values.begin(), first, first + 1);
								std::rotate(choices.begin(), choices.begin() + offset, choices.begin() + offset + 1);
								current = (int)(std::find(values.begin(), values.end(), value) - values.begin());
							}
						}
						const int selected = Choose(label, choices, current);
						if (selected < 0) {
							return;
						}
						value = values[selected];
					} else {
						if (!d) {
							d = 1;
						}
						if (ptr == &g_Config.iGPUBackend) {
							for (int tries = 0; tries < info.choiceCount; ++tries) {
								value = (value + d + info.choiceCount) % info.choiceCount;
								if (g_Config.IsBackendEnabled((GPUBackend)value)) {
									break;
								}
							}
						} else if (info.HasChoices()) {
							value = info.choiceMin + (value - info.choiceMin + d + info.choiceCount) % info.choiceCount;
						} else {
							value = std::clamp(value + d * std::max(1, (int)info.step), info.negativeLabel ? -1 : (int)info.minValue,
											   (int)info.maxValue);
						}
					}
					if (info.onChanged) {
						info.onChanged();
					}
					if (ptr == &g_Config.iGPUBackend) {
						SelectGraphicsBackend(value);
					} else if (ptr == &g_Config.iPSPModel) {
						confirmPSPModel(previousModel);
					} else if (ptr == &g_Config.iUISoundStyle) {
						g_BackgroundAudio.SFX().ReloadSamples();
					} else if (ptr == &g_Config.iUIVolume && g_Config.bUISound && value > 0) {
						Sound(1);
					}
				};
			} else if (setting->type_ == ConfigSetting::Type::TYPE_FLOAT && info.HasRange()) {
				row.value = StringFromFormat("%.2f", *(float *)ptr);
				row.stepped = true;
				setDefault(StringFromFormat("%.2f", setting->GetDefaultFloat()), *(float *)ptr == setting->GetDefaultFloat());
				row.change = [this, ptr, info, setting, label = row.label](int d) {
					const float step = info.step > info.maxValue - info.minValue ? .01f : std::max(.01f, info.step);
					if (d == 0) {
						if (!Number(label, (float *)ptr, info.minValue, info.maxValue, step, setting->GetDefaultFloat())) {
							return;
						}
					} else {
						*(float *)ptr = std::clamp(*(float *)ptr + d * step, info.minValue, info.maxValue);
					}
					if (info.onChanged) {
						info.onChanged();
					}
				};
			} else if (setting->type_ == ConfigSetting::Type::TYPE_STRING) {
				const std::string key = Lower(std::string(setting->IniKey()));
				const bool secret = key.find("password") != std::string::npos || key.find("token") != std::string::npos ||
									key.find("apikey") != std::string::npos;
				row.value = secret ? std::string(Tr(((std::string *)ptr)->empty() ? "Not set" : "Configured")) : *(std::string *)ptr;
				row.change = [this, ptr, info, label = row.label, secret](int) {
					if (Prompt(label, (std::string *)ptr, secret) && info.onChanged) {
						info.onChanged();
					}
				};
			} else if (setting->type_ == ConfigSetting::Type::TYPE_PATH) {
				row.value = ((Path *)ptr)->ToVisualString();
				row.change = [this, ptr](int) {
					const auto folder = Browse(*(Path *)ptr, true);
					if (!folder.empty()) {
						*(Path *)ptr = Path(folder);
					}
				};
			} else if (setting->type_ == ConfigSetting::Type::TYPE_INT || setting->type_ == ConfigSetting::Type::TYPE_FLOAT ||
					   setting->type_ == ConfigSetting::Type::TYPE_UINT32 || setting->type_ == ConfigSetting::Type::TYPE_UINT64 ||
					   setting->type_ == ConfigSetting::Type::TYPE_STRING_VECTOR) {
				Section value;
				setting->WriteToIniSection(ref.block, &value);
				value.Get(setting->IniKey(), &row.value);
				row.change = [this, ref, label = row.label](int) {
					Section value;
					ref.setting->WriteToIniSection(ref.block, &value);
					std::string text;
					value.Get(ref.setting->IniKey(), &text);
					if (!Prompt(label, &text)) {
						return;
					}
					bool valid = true;
					if (ref.setting->type_ == ConfigSetting::Type::TYPE_INT) {
						int v;
						valid = TryParse(text, &v);
					} else if (ref.setting->type_ == ConfigSetting::Type::TYPE_UINT32) {
						uint32_t v;
						valid = TryParse(text, &v);
					} else if (ref.setting->type_ == ConfigSetting::Type::TYPE_UINT64) {
						uint64_t v;
						valid = TryParse(text, &v);
					} else if (ref.setting->type_ == ConfigSetting::Type::TYPE_FLOAT) {
						float v;
						valid = TryParse(text, &v) && std::isfinite(v);
					}
					if (!valid) {
						Message("Invalid value", "Enter a valid number.");
						return;
					}
					value.Set(ref.setting->IniKey(), text);
					ref.setting->ReadFromIniSection(ref.block, &value, false);
					if (ref.setting->Info().onChanged) {
						ref.setting->Info().onChanged();
					}
				};
			} else {
				continue;
			}
			if ((key == "UISoundTheme" && !FirmwareSounds::Available()) ||
				(key == "HomeScreenStyle" && !ImposeHomeScreen::FirmwareArtAvailable()) ||
				(key == "GameBootAnimation" && !GameBootAnimation::Available())) {
				row.description += "\n\n" + std::string(Tr("Requires installed PSP firmware."));
			}
			if (key == "SwitchHandheldGpuBoost") {
				row.description += "\n\n" + std::string(Tr("Handheld, the GPU runs at 460.8 MHz in place of 307.2 MHz. This costs battery."));
			}
			rows.push_back(std::move(row));
		}
		return rows;
	});
}

void Launcher::AchievementSettings(Entry *entry) {
	Achievements::UpdateSettings();
	Rows("RetroAchievements", [&] {
		std::vector<Row> rows;
		auto boolean = [&](const char *label, bool *value) {
			rows.push_back({label, Toggle{*value}, [value](int) { *value = !*value; }});
		};
		rows.push_back({"Achievements enabled", Toggle{g_Config.bAchievementsEnable}, [&](int) {
							g_Config.bAchievementsEnable = !g_Config.bAchievementsEnable;
							Achievements::UpdateSettings();
						}});
		std::string error;
		const bool loggedIn = Achievements::IsLoggedIn();
		std::string account(Tr(loggedIn ? "Logged in" : Achievements::IsBlockingExecution() ? "Signing in..." : "Logged out"));
		if (Achievements::LoginProblems(&error)) {
			account = Tr("Sign-in error");
		}
		rows.push_back(
			{"Account", account, [this, error, account](int) { Message("RetroAchievements account", error.empty() ? account : error); }});
		if (loggedIn) {
			const rc_client_user_t *user = rc_client_get_user_info(Achievements::GetClient());
			rows.push_back({"Username", user && user->username ? user->username : g_Config.sAchievementsUserName});
			rows.push_back({"Log out", ">", [&](int) {
								if (Ask("Log out?", "RetroAchievements")) {
									Achievements::Logout();
								}
							}});
		} else {
			rows.push_back({"Username", g_Config.sAchievementsUserName,
							[&](int) { Prompt("RetroAchievements username", &g_Config.sAchievementsUserName); }});
			rows.push_back(
				{"Log in", ">", [&](int) {
					 if (!g_Config.bAchievementsEnable) {
						 Message("Achievements are disabled", "Enable achievements before signing in.");
						 return;
					 }
					 std::string password;
					 if (g_Config.sAchievementsUserName.empty() && !Prompt("RetroAchievements username", &g_Config.sAchievementsUserName)) {
						 return;
					 }
					 if (!Prompt("RetroAchievements password", &password, true) || password.empty()) {
						 return;
					 }
					 const bool started =
						 Achievements::GetClient() && Achievements::LoginAsync(g_Config.sAchievementsUserName.c_str(), password.c_str());
					 std::fill(password.begin(), password.end(), '\0');
					 password.clear();
					 if (!started) {
						 Message("Could not start sign-in", "Check that achievements are enabled and another sign-in is not in progress.");
						 return;
					 }
					 bool cancelled = false;
					 while (Frame() && Achievements::IsBlockingExecution()) {
						 SDL_Event event{};
						 while (Poll(&event)) {
							 if (Back(event)) {
								 Achievements::Logout();
								 cancelled = true;
							 }
						 }
						 Status(Tr("Signing in to RetroAchievements..."), {});
						 Footer("B  Cancel");
						 Present();
					 }
					 if (!running_ && Achievements::IsBlockingExecution()) {
						 Achievements::Logout();
					 }
					 if (!cancelled && running_) {
						 if (Achievements::IsLoggedIn()) {
							 Message("Signed in", g_Config.sAchievementsUserName);
						 } else {
							 Message("Sign-in failed", "Check your username, password and network connection.");
						 }
					 }
				 }});
		}
		rows.push_back({"Achievements and leaderboards", ">", [&](int) { AchievementBrowser(entry); }});
		boolean("Hardcore Mode (no savestates)", &g_Config.bAchievementsHardcoreMode);
		boolean("Sound effects", &g_Config.bAchievementsSoundEffects);
		rows.push_back({"Achievement sound volume", Stepped(StringFromInt(g_Config.iAchievementVolume) + "%"), [&](int d) {
							if (!d) {
								float volume = g_Config.iAchievementVolume;
								if (Number("Achievement sound volume", &volume, VOLUME_OFF, VOLUMEHI_FULL, 1,
										   Config::GetDefaultValueInt(&g_Config.iAchievementVolume),
										   [](float value) { return StringFromInt((int)std::round(value)) + "%"; })) {
									g_Config.iAchievementVolume = (int)std::round(volume);
								}
							} else {
								g_Config.iAchievementVolume = std::clamp(g_Config.iAchievementVolume + d * 5, VOLUME_OFF, VOLUMEHI_FULL);
							}
						}});
		boolean("Encore Mode", &g_Config.bAchievementsEncoreMode);
		boolean("Unofficial achievements", &g_Config.bAchievementsUnofficial);
		rows.push_back({"Notification positions", ">", [&](int) {
							Rows("Notification positions", [&] {
								static const char *positions[] = {"None",		"Bottom Left", "Bottom Center", "Bottom Right", "Top Left",
																  "Top Center", "Top Right",   "Center Left",	"Center Right"};
								std::vector<Row> notifications;
								const std::pair<const char *, int *> values[] = {
									{"Achievement unlocked", &g_Config.iAchievementsUnlockedPos},
									{"Challenge indicator", &g_Config.iAchievementsChallengePos},
									{"Achievement progress", &g_Config.iAchievementsProgressPos},
									{"Leaderboard tracker", &g_Config.iAchievementsLeaderboardTrackerPos},
									{"Leaderboard attempt", &g_Config.iAchievementsLeaderboardStartedOrFailedPos},
									{"Leaderboard submitted", &g_Config.iAchievementsLeaderboardSubmittedPos},
								};
								for (const auto &[label, value] : values) {
									notifications.push_back({label, Stepped(positions[std::clamp(*value + 1, 0, 8)]), [&, value, label](int d) {
																 if (d) {
																	 *value = (*value + 1 + d + 9) % 9 - 1;
																 } else {
																	 std::vector<std::string> choices;
																	 for (const char *position : positions) {
																		 choices.emplace_back(Tr(position));
																	 }
																	 const int selected = Choose(label, choices, std::clamp(*value + 1, 0, 8));
																	 if (selected >= 0) {
																		 *value = selected - 1;
																	 }
																 }
															 }});
								}
								return notifications;
							});
						}});
		rows.push_back(
			{"Website / register", ">", [&](int) { System_LaunchUrl(LaunchUrlType::BROWSER_URL, "https://retroachievements.org/"); }});
		return rows;
	});
	if (entry) {
		rail_->updateAchievements = true;
	}
}

void Launcher::FirmwareSettings() {
	const Path root = GetSysDirectory(DIRECTORY_NAND);
	InstalledFirmwareInfo info;
	auto scan = [&] { Busy("Reading installed firmware", [&](const auto &) { ReadInstalledFirmwareInfo(root, &info); }); };
	scan();
	Rows("PSP firmware", [&] {
		return std::vector<Row>{
			{"Installed firmware",
			 info.version.empty() ? std::string(Tr(info.anythingInstalled ? "Partial firmware" : "None")) : info.version,
			 [&](int) {
				 Message("Installed firmware",
						 StringFromFormat(
							 Tr("Version: %s\nBuild: %s\nTarget: %s\nFonts: %d\nKernel modules: %d\nFiles: %d\nSize: %s\n\n%s").data(),
							 info.version.c_str(), info.buildDate.c_str(), info.target.c_str(), info.fontCount, info.kernelModuleCount,
							 info.fileCount, NiceSizeFormat(info.totalSize).c_str(), root.ToVisualString().c_str()));
			 }},
			{"Launch XMB", info.hasVsh ? info.version : std::string(Tr("Not installed")),
			 [&](int) {
				 if (!info.hasVsh || !FirmwareVersionSupportsVSH(info.version)) {
					 Message("XMB unavailable", "Install a supported PSP firmware to launch the PSP XMB.");
					 return;
				 }
				 LaunchXMB();
			 }},
			{"Install PSP firmware update", ">",
			 [&](int) {
				 const std::string selected = Browse(Path(), false);
				 if (selected.empty() ||
					 !Ask("Install firmware?", info.anythingInstalled ? "Replace the installed firmware with the selected updater"
																	  : "Install the selected PSP updater")) {
					 return;
				 }
				 bool ok = false;
				 std::string error;
				 PSARUnpackStats stats;
				 Busy(
					 "Installing PSP firmware",
					 [&](const auto &) {
						 PSARUnpackOptions options;
						 options.model = EmulatedModelGeneration();
						 options.progress = [&](float value) { operationProgress_ = value; };
						 ok = InstallFirmware(Path(selected), root, options, &stats, &error);
					 },
					 false);
				 Message(ok ? "Firmware installed" : "Firmware installation failed",
						 ok ? stats.firmwareVersion + "\n" + StringFromFormat(Tr("%d files").data(), stats.written) : error);
				 if (ok) {
					 g_BackgroundAudio.SFX().ReloadSamples();
					 RefreshXmb();
				 }
				 scan();
			 }},
			{"Install or upgrade firmware from game discs", Toggle{g_Config.bAutoUpgradeFirmware},
			 [&](int) { g_Config.bAutoUpgradeFirmware = !g_Config.bAutoUpgradeFirmware; }},
			{"Back up firmware", ">",
			 [&](int) {
				 const std::string selected = Browse(Path(), true);
				 if (selected.empty()) {
					 return;
				 }
				 const Path target = Path(selected) / "PPSSPP-NAND-backup";
				 if (File::Exists(target) && !Ask("Replace firmware backup files?", target.ToVisualString())) {
					 return;
				 }
				 bool ok = false;
				 Busy("Backing up firmware", [&](const auto &cancel) { ok = CopyTree(root, target, cancel); });
				 if (!ok) {
					 Message("Backup incomplete", "Check the destination folder and free space.");
				 }
			 }},
			{"Browse firmware files", ">", [&](int) { FileManager(root); }},
			{"Uninstall firmware", ">",
			 [&](int) {
				 if (!info.anythingInstalled || !Ask("Uninstall firmware?", "Delete the installed flash0, flash1 and IPL files", "Uninstall")) {
					 return;
				 }
				 bool ok = false;
				 std::string error;
				 Busy("Uninstalling firmware", [&](const auto &) { ok = EraseInstalledFirmware(root, &error); }, false);
				 if (!ok) {
					 Message("Could not uninstall firmware", error);
				 } else {
					 g_BackgroundAudio.SFX().ReloadSamples();
					 RefreshXmb();
				 }
				 scan();
			 }},
		};
	});
}

void Launcher::AdhocServerSettings() {
	AdhocLoadServerList(AdhocLoadListMode::AllSourcesAsync);

	auto containsHost = [](const std::vector<std::string> &list, std::string_view host) {
		for (const auto &item : list) {
			if (equalsNoCase(item, host)) {
				return true;
			}
		}
		return false;
	};
	auto removeHost = [](std::vector<std::string> &list, std::string_view host) {
		list.erase(std::remove_if(list.begin(), list.end(), [&](const std::string &item) { return equalsNoCase(item, host); }), list.end());
	};

	auto showServerStatus = [&](const AdhocServerListEntry &server) {
		const bool hasJson = !server.dataJsonUrl.empty();
		const bool hasXml = !server.statusXmlUrl.empty();
		if (!hasJson && !hasXml) {
			std::string detail = server.host;
			if (!server.location.empty()) {
				detail += "\n" + server.location;
			}
			if (server.mode == AdhocDataMode::AemuPostoffice) {
				detail += "\nRelay (AEMU Postoffice)";
			}
			if (!server.description.empty()) {
				detail += "\n\n" + server.description;
			}
			Message(server.name.empty() ? server.host : server.name, detail);
			return;
		}
		std::string payload;
		bool ok = false;
		const std::string &url = hasJson ? server.dataJsonUrl : server.statusXmlUrl;
		if (!Busy("Fetching server status", [&](const auto &cancel) { ok = FetchUrl(url, &payload, cancel, 1024 * 1024); })) {
			return;
		}
		if (!ok || payload.empty()) {
			Message("Could not load server status", server.host);
			return;
		}
		const std::vector<AdhocGame> games = hasJson ? ParseDataJson(payload) : ParseStatusXML(payload);
		int totalUsers = 0;
		for (const auto &g : games) {
			totalUsers += g.usercount;
		}
		RowPage statusPage;
		statusPage.context = StringFromFormat("%s  •  %d %s", server.host.c_str(), totalUsers,
											  totalUsers == 1 ? Tr("player").data() : Tr("players").data());
		statusPage.horizontalChanges = false;
		Rows(server.name.empty() ? server.host : server.name,
			 [&] {
				 std::vector<Row> statusRows;
				 if (games.empty()) {
					 statusRows.push_back({"No active games right now", ""});
					 return statusRows;
				 }
				 for (const auto &game : games) {
					 std::string rooms;
					 for (const auto &group : game.groups) {
						 if (!rooms.empty()) {
							 rooms += "\n";
						 }
						 rooms += StringFromFormat("%s (%d)", group.name.c_str(), group.usercount);
					 }
					 statusRows.push_back(
						 {game.name, StringFromFormat("%d", game.usercount),
						  [this, game, rooms](int) { Message(game.name, rooms.empty() ? std::string(Tr("No rooms listed.")) : rooms); }, {}, true,
						  rooms});
				 }
				 return statusRows;
			 },
			 -1, statusPage);
	};

	struct ServerRowMeta {
		bool isCustom = false;
		bool hasEntry = false;
		AdhocServerListEntry entry;
	};
	std::vector<ServerRowMeta> rowMeta;

	RowPage page;
	page.horizontalChanges = false;
	page.hints = "A  Select        X  Live status        Y  Remove        B  Back";
	page.input = [&](int selected, const SDL_Event &event) {
		if (selected < 0 || selected >= (int)rowMeta.size()) {
			return false;
		}
		const auto &meta = rowMeta[selected];
		if (meta.hasEntry && Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
			showServerStatus(meta.entry);
			return true;
		}
		if (meta.isCustom && Button(event, SDL_GAMEPAD_BUTTON_WEST, SDLK_Y)) {
			if (Ask("Remove custom server?", meta.entry.host)) {
				removeHost(g_Config.vCustomAdhocServerList, meta.entry.host);
				removeHost(g_Config.vCustomAdhocServerListWithRelay, meta.entry.host);
				if (equalsNoCase(g_Config.sProAdhocServer, meta.entry.host)) {
					g_Config.sProAdhocServer = "localhost";
				}
			}
			return true;
		}
		return false;
	};

	Rows(
		"AdHoc server",
		[&] {
			std::vector<Row> rows;
			rowMeta.clear();

			AdhocServerListEntry currentEntry;
			const bool knownCurrent = !g_Config.sProAdhocServer.empty() && AdhocGetServerByHost(g_Config.sProAdhocServer, &currentEntry);
			std::string currentLabel = knownCurrent && !currentEntry.name.empty() ? currentEntry.name : g_Config.sProAdhocServer;
			if (knownCurrent && currentEntry.mode == AdhocDataMode::AemuPostoffice) {
				currentLabel += " (Relay)";
			}
			rows.push_back({"Selected server", currentLabel,
							[&, knownCurrent, currentEntry](int) {
								if (knownCurrent) {
									showServerStatus(currentEntry);
								} else {
									Message("Selected server", g_Config.sProAdhocServer);
								}
							}});
			rowMeta.push_back({false, knownCurrent, currentEntry});

			rows.push_back({"Add custom server", "+", [&](int) {
								std::string host;
								if (!Prompt("Hostname or IP", &host)) {
									return;
								}
								host = StripSpaces(host);
								if (host.empty()) {
									return;
								}
								const bool useRelay = Ask("Use AEMU Postoffice relay?",
														  "Enable this if the server supports AEMU Postoffice relay connections.");
								removeHost(g_Config.vCustomAdhocServerList, host);
								removeHost(g_Config.vCustomAdhocServerListWithRelay, host);
								if (useRelay) {
									g_Config.vCustomAdhocServerListWithRelay.insert(g_Config.vCustomAdhocServerListWithRelay.begin(), host);
								} else {
									g_Config.vCustomAdhocServerList.insert(g_Config.vCustomAdhocServerList.begin(), host);
								}
								g_Config.sProAdhocServer = host;
							}});
			rowMeta.push_back({});

			// Built-in local server option.
			{
				const bool selected = equalsNoCase(g_Config.sProAdhocServer, "localhost");
				rows.push_back({"localhost (Built-in)", selected ? "Selected" : "",
								[](int) { g_Config.sProAdhocServer = "localhost"; }, {}, true,
								std::string(Tr("Use the built-in local ad hoc server on this device."))});
				AdhocServerListEntry local;
				local.name = "localhost";
				local.host = "localhost";
				rowMeta.push_back({false, true, local});
			}

			// Custom servers (relay first, then direct).
			for (const auto &host : g_Config.vCustomAdhocServerListWithRelay) {
				const bool selected = equalsNoCase(g_Config.sProAdhocServer, host);
				rows.push_back({host + " (Relay)", selected ? "Selected" : "Custom",
								[host](int) { g_Config.sProAdhocServer = host; }});
				AdhocServerListEntry custom;
				custom.name = host;
				custom.host = host;
				custom.mode = AdhocDataMode::AemuPostoffice;
				rowMeta.push_back({true, true, custom});
			}
			for (const auto &host : g_Config.vCustomAdhocServerList) {
				if (containsHost(g_Config.vCustomAdhocServerListWithRelay, host)) {
					continue;
				}
				const bool selected = equalsNoCase(g_Config.sProAdhocServer, host);
				rows.push_back({host, selected ? "Selected" : "Custom", [host](int) { g_Config.sProAdhocServer = host; }});
				AdhocServerListEntry custom;
				custom.name = host;
				custom.host = host;
				rowMeta.push_back({true, true, custom});
			}

			// Public servers from adhocservers.json (including SWAENET).
			for (const auto &server : AdhocGetServerList(AdhocLoadListMode::CacheOnlySync)) {
				if (server.hidden || server.host.empty() || equalsNoCase(server.host, "localhost")) {
					continue;
				}
				const bool selected = equalsNoCase(g_Config.sProAdhocServer, server.host);
				std::string title = server.name.empty() ? server.host : server.name;
				if (server.mode == AdhocDataMode::AemuPostoffice) {
					title += " (Relay)";
				}
				std::string right = selected ? std::string(Tr("Selected")) : server.location;
				std::string help = server.host;
				if (!server.location.empty()) {
					help += "  •  " + server.location;
				}
				if (!server.description.empty()) {
					help += "\n\n" + server.description;
				}
				rows.push_back({title, right, [host = server.host](int) { g_Config.sProAdhocServer = host; }, {}, true, help});
				rowMeta.push_back({false, true, server});
			}

			return rows;
		},
		-1, page);
}

void Launcher::TexturePacks(Entry &entry) {
	if (!EnsureGameInfo(entry)) {
		return;
	}
	if (!BeginGameConfig(entry)) {
		return;
	}
	const Path directory = GetSysDirectory(DIRECTORY_TEXTURES) / entry.id;
	Rows("Texture packs", [&] {
		const bool installed = File::Exists(directory / "textures.ini") || File::Exists(directory / "textures.zip");
		return std::vector<Row>{
			{"Replace textures", Toggle{g_Config.bReplaceTextures},
			 [&](int) { g_Config.bReplaceTextures = !g_Config.bReplaceTextures; }},
			{"Save new textures", Toggle{g_Config.bSaveNewTextures},
			 [&](int) { g_Config.bSaveNewTextures = !g_Config.bSaveNewTextures; }},
			{"Browse texture pack", installed ? "Installed" : "No textures.ini",
			 [&](int) {
				 File::CreateFullPath(directory);
				 FileManager(directory);
			 }},
			{"Import texture pack ZIP", ">",
			 [&](int) {
				 const std::string path = Browse(Path(), false);
				 if (!path.empty()) {
					 LaunchFile(Path(path));
				 }
			 }},
			{"Delete texture pack", ">",
			 [&](int) {
				 if (!Ask("Delete texture pack?", entry.title, "Delete")) {
					 return;
				 }
				 bool ok = false;
				 Busy("Deleting texture pack", [&](const auto &cancel) { ok = DeleteTree(directory, cancel); });
				 if (!ok) {
					 Message("Delete incomplete", directory.ToVisualString());
				 }
			 }},
		};
	});
	EndGameConfig(entry);
}

void Launcher::Compression(Entry &entry) {
	const auto container = GamePacker::DetectContainer(entry.path, nullptr);
	const auto options = GamePacker::ListOptions(container);
	if (options.empty()) {
		Message("Compression unavailable", "Select an ISO, CSO, CHD or PSN EBOOT image.");
		return;
	}
	bool keepOriginal = true;
	Rows("Compress / extract game", [&] {
		std::vector<Row> rows{{"Keep original", Toggle{keepOriginal}, [&](int) { keepOriginal = !keepOriginal; }}};
		for (const auto &option : options) {
			rows.push_back({option.title,
							">",
							[&, option](int) {
								if (!GamePacker::CanStart()) {
									Message("Another operation is active", "Wait for the current compression or installation to finish.");
									return;
								}
								if (!keepOriginal && !Ask("Replace original game?", entry.title)) {
									return;
								}
								if (!GamePacker::Start(entry.path, option, keepOriginal)) {
									Message("Could not start compression", entry.path.ToVisualString());
									return;
								}
								bool cancelled = false;
								while (Frame() && GamePacker::IsBusy()) {
									SDL_Event event{};
									while (Poll(&event)) {
										if (Back(event)) {
											GamePacker::Abort();
											cancelled = true;
										}
									}
									GamePacker::Status status{};
									GamePacker::GetStatus(&status);
									Status(status.label, StringFromFormat("%.1f%%", status.progress * 100.f), std::max(0.f, status.progress));
									Footer("B  Cancel");
									Present();
								}
								if (running_ && !cancelled) {
									const auto result = GamePacker::LastResult();
									Message(result.success ? "Compression complete" : "Compression failed",
											result.newPath.ToVisualString());
								}
							},
							{},
							true,
							option.description});
		}
		return rows;
	});
}

void Launcher::Settings() {
	Rail rail;
	rail.categories = {
		{"I_QM_BRUSH", "Launcher", [&] { Appearance(); }},
		{"I_QM_FOLDER", "Library & storage", [&] { LibrarySettings(); }},
		{"I_QM_CUP", "RetroAchievements", [&] { AchievementSettings(); }},
		{"I_QM_FRAMES", "Frame Generation", [&] { FrameGeneration(); }},
		{"I_QM_SYSTEM", "CPU / Emulation", [&] { ConfigSettings("CPU"); }},
		{"I_QM_DISPLAY", "Graphics", [&] { ConfigSettings("Graphics"); }},
		{"I_QM_PAD", "Controller / Input", [&] { Controls(); }},
		{"I_QM_SOUND", "Audio", [&] { ConfigSettings("Sound"); }},
		{"I_QM_PSP", "PSP system", [&] { ConfigSettings("SystemParam"); }},
		{"I_QM_NETWORK", "Networking", [&] { ConfigSettings("Network"); }},
	};
	SettingsPages(std::move(rail));
	// Commit one settings session when returning to the library, not each submenu.
	Save();
	RefreshProducts();
	FilterLibrary();
}

int Launcher::FinishArtworkPicker(int result) {
	cancelArtwork_ = true;
	std::lock_guard<std::mutex> lock(decodeMutex_);
	decodeQueue_.erase(std::remove_if(decodeQueue_.begin(), decodeQueue_.end(),
									  [&](const Decode &request) {
										  if (!request.url.empty()) {
											  pendingArt_.erase(request.key);
											  return true;
										  }
										  return false;
									  }),
					   decodeQueue_.end());
	return result;
}

int Launcher::ArtworkPicker(const std::vector<SteamGridDBArtwork> &artwork, bool background, bool icons, UiText rawgameName) {
	if (artwork.empty()) {
		Message("No artwork", "SteamGridDB returned no matching images.");
		return FinishArtworkPicker(-1);
	}
	const std::string gameName((std::string_view)rawgameName);
	cancelArtwork_ = false;
	int selected = 0, top = 0;
	constexpr int columns = 5, perPage = 10, rowHeight = 51, visible = 10;
	const SDL_FRect preview = background ? SDL_FRect{MARGIN + 20, TOP + 20, 640, 360} : SDL_FRect{MARGIN + 20, TOP + 20, 260, 390};
	const float panelX = preview.x + preview.w + 38, listX = panelX + 14, listWidth = WIDTH - MARGIN - 14 - listX;
	const auto iconRect = [](int cell) { return SDL_FRect{MARGIN + 34.f + cell % columns * 226, TOP + 24.f + cell / columns * 248, 190, 190}; };
	RetryArtwork();
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				return FinishArtworkPicker(-1);
			}
			if (icons && Button(event, SDL_GAMEPAD_BUTTON_WEST, SDLK_Y)) {
				return FinishArtworkPicker(-2);
			}
			if (Confirm(event)) {
				return FinishArtworkPicker(selected);
			}
			const int direction = Navigate(event);
			if (direction) {
				const int delta = icons			  ? (std::abs(direction) == 2 ? (direction > 0 ? columns : -columns) : direction)
								  : direction > 0 ? 1
												  : -1;
				selected = std::clamp(selected + delta, 0, (int)artwork.size() - 1);
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDLK_PAGEUP)) {
				selected = std::max(0, selected - (icons ? perPage : visible));
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDLK_PAGEDOWN)) {
				selected = std::min((int)artwork.size() - 1, selected + (icons ? perPage : visible));
			}
			if (event.type == SDL_EVENT_MOUSE_WHEEL) {
				selected = std::clamp(selected - (int)event.wheel.y, 0, (int)artwork.size() - 1);
			}
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const float x = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x;
				const float y = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y;
				if (y < TOP - 8 || y >= FOOTER_TOP) {
					return FinishArtworkPicker(-1);
				}
				if (icons) {
					const int first = selected / perPage * perPage;
					for (int i = first; i < std::min(first + perPage, (int)artwork.size()); ++i) {
						const SDL_FRect rect = iconRect(i - first);
						const SDL_FPoint point{x, y};
						if (SDL_PointInRectFloat(&point, &rect)) {
							return FinishArtworkPicker(i);
						}
					}
				} else if (x >= listX && x < listX + listWidth && y >= TOP + 12 && y < TOP + 12 + visible * rowHeight) {
					const int hit = top + (int)((y - TOP - 12) / rowHeight);
					if (hit < (int)artwork.size()) {
						return FinishArtworkPicker(hit);
					}
				}
			}
		}
		top = std::clamp(top, std::max(0, selected - visible + 1), selected);
		Background(PAGE_DIM);
		PageHeader(icons ? "Shortcut icon" : background ? "Choose Classic background" : "Choose cover", gameName, "SteamGridDB");
		auto image = [&](int index, SDL_FRect rect) {
			const auto &item = artwork[index];
			const std::string &url = item.thumbnailUrl.empty() ? item.url : item.thumbnailUrl;
			if (auto *texture = RemoteImage(url)) {
				SDL_SetTextureAlphaMod(texture, 255);
				Picture(texture, rect, 14, icons, true);
			} else {
				Line(rect, "Loading...", 19, SOFT, 0);
			}
		};
		if (icons) {
			Panel(MARGIN, TOP, WIDTH - MARGIN * 2, PANEL_HEIGHT);
			const int first = selected / perPage * perPage;
			for (int i = first; i < std::min(first + perPage, (int)artwork.size()); ++i) {
				const SDL_FRect rect = iconRect(i - first);
				if (i == selected) {
					Ring(rect, 14);
				}
				Round(rect.x, rect.y, rect.w, rect.h, 14, {22, 32, 52, 255});
				image(i, rect);
			}
		} else {
			Panel(MARGIN, TOP, preview.w + 40, preview.h + 40);
			image(selected, preview);
			Panel(panelX, TOP, WIDTH - MARGIN - panelX, std::min(visible, (int)artwork.size()) * rowHeight + 24.f);
			for (int i = top; i < std::min(top + visible, (int)artwork.size()); ++i) {
				const float y = TOP + 12 + (i - top) * (float)rowHeight;
				const SDL_FRect row{listX + 16, y, listWidth - 32, rowHeight};
				if (i == selected) {
					Round(listX, y, listWidth, rowHeight, 14, INK);
				}
				Line(row, StringFromFormat(Tr("Artwork %zu").data(), (size_t)i + 1), 20, i == selected ? ON_INK : INK);
				Line(row, StringFromFormat("%d x %d", artwork[i].width, artwork[i].height), 18, i == selected ? ON_INK : SOFT, 1);
			}
		}
		Footer(icons ? "A  Select        Y  Image file        B  Back" : "A  Select        B  Back");
		Present();
	}
	return FinishArtworkPicker(-1);
}

void Launcher::DownloadArtwork(Entry &entry, bool background) {
	if (g_Config.sSteamGridDBAPIKey.empty() && !Prompt("SteamGridDB API key", &g_Config.sSteamGridDBAPIKey, true)) {
		return;
	}
	std::string query = entry.title;
	std::vector<SteamGridDBGame> matches;
	int game = -1;
	for (;;) {
		SteamGridDBResult status = SteamGridDBResult::Cancelled;
		if (!Busy("Searching SteamGridDB",
				  [&](const auto &cancel) { status = SteamGridDB_Search(g_Config.sSteamGridDBAPIKey, query, &matches, &cancel); })) {
			return;
		}
		if (status != SteamGridDBResult::OK && status != SteamGridDBResult::NotFound) {
			Message("SteamGridDB", SteamGridDB_ResultMessage(status));
			return;
		}
		std::vector<std::string> labels{std::string(Tr("Custom search..."))};
		for (const auto &match : matches) {
			labels.push_back(match.name);
		}
		game = Choose("Choose game", labels);
		if (game < 0) {
			return;
		}
		if (game > 0) {
			--game;
			break;
		}
		if (!Prompt("Search SteamGridDB", &query)) {
			return;
		}
		matches.clear();
	}
	for (int pass = 0; pass < (background ? 1 : 2); ++pass) {
		const bool backdrop = background || pass == 1;
		std::vector<SteamGridDBArtwork> artwork;
		SteamGridDBResult status = SteamGridDBResult::Cancelled;
		if (!Busy("Fetching artwork", [&](const auto &cancel) {
				status = SteamGridDB_GetArtwork(g_Config.sSteamGridDBAPIKey, matches[game].id, backdrop, &artwork, &cancel);
			})) {
			return;
		}
		if (status != SteamGridDBResult::OK) {
			if (!backdrop || status != SteamGridDBResult::NotFound) {
				Message("SteamGridDB", SteamGridDB_ResultMessage(status));
			}
			return;
		}
		const int choice = ArtworkPicker(artwork, backdrop, false, matches[game].name);
		if (choice < 0) {
			return;
		}
		bool saved = false;
		if (!Busy("Downloading artwork", [&](const auto &cancel) {
				std::vector<uint8_t> data;
				status = SteamGridDB_DownloadImage(artwork[choice].url, &data, &cancel);
				if (status != SteamGridDBResult::OK || cancel) {
					return;
				}
				saved = ReplaceFile(Path(std::string(ART_DIRECTORY) + "/" + entry.key + (backdrop ? ".background.png" : ".cover.png")),
									std::string_view((const char *)data.data(), data.size()));
			})) {
			return;
		}
		if (!saved) {
			Message("Could not save artwork",
					status == SteamGridDBResult::OK ? "Check available storage space." : SteamGridDB_ResultMessage(status));
			return;
		}
		InvalidateArtwork(entry);
	}
}

void Launcher::ImportCover(Entry &entry) {
	const std::string selected = Browse(entry.path.NavigateUp(), false, true);
	if (selected.empty()) {
		return;
	}
	bool imported = false;
	const bool completed = Busy("Importing local cover", [&](const auto &cancel) {
		std::string data;
		if (File::GetFileSize(Path(selected)) > 24 * 1024 * 1024 || !File::ReadBinaryFileToString(Path(selected), &data) || cancel) {
			return;
		}
		int width = 0, height = 0;
		uint8_t *pixels = DecodeArtwork(data, &width, &height);
		const Path output(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png"), temporary(output.ToString() + ".tmp");
		if (pixels && !cancel && pngSave(temporary, pixels, width, height, 4)) {
			imported = !cancel && SwitchStorage::RenameOver(temporary, output);
		}
		free(pixels);
		if (!imported) {
			File::Delete(temporary);
		}
	});
	if (imported) {
		InvalidateArtwork(entry);
	} else if (completed) {
		Message("Cover import failed", "Choose a valid PNG or JPEG image up to 4096 x 4096 pixels, and check available storage space.");
	}
}

void Launcher::CoverSettings(Entry &entry) {
	int selection = 0;
	bool hasCustom = File::Exists(Path(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png"));
	const SDL_FRect cards[] = {{378, TOP, WIDTH - MARGIN - 378, 206}, {378, TOP + 224, WIDTH - MARGIN - 378, 206}};
	const char *titles[] = {"Download cover from SteamGridDB", "Choose local cover"};
	const char *kinds[] = {"Online artwork", "Local image"};
	const char *icons[] = {"I_QM_DOWNLOAD", "I_QM_FOLDER"};
	const char *descriptions[] = {"Choose a game cover, then select optional background artwork for the Classic theme.",
								  "Choose a PNG or JPEG image from SD, USB or SMB storage."};
	repeatDirection_ = 0;
	stickNavigation_.Reset();
	const Restore backdrop(backdrop_, std::function<void()>([&] {
		Background(PAGE_DIM);
		PageHeader("Cover settings", entry.title);
		Panel(MARGIN, TOP, 300, 430);
		Cover(entry, {MARGIN + 20, TOP + 20, 260, 390}, false, ".large");
		for (int i = 0; i < 2; ++i) {
			const auto &card = cards[i];
			Panel(card.x, card.y, card.w, card.h, selection == i);
			Symbol(icons[i], card.x + 42, card.y + 42, 44, i ? ORANGE : BLUE);
			const float x = card.x + 84, width = card.w - 84 - 24;
			Line({x, card.y + 20, width, 24}, kinds[i], 17, SOFT);
			Line({x, card.y + 44, width, 36}, titles[i], 23, INK, -1, selection == i, true);
			Wrapped(x, card.y + 92, width, Tr(descriptions[i]), 18, 4, SOFT);
		}
	}));
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				return;
			}
			const int direction = Navigate(event);
			if (direction) {
				selection = direction > 0 ? 1 : 0;
			}
			bool activate = Confirm(event);
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const SDL_FPoint point{event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x,
									   event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y};
				if (point.y < TOP - 8 || point.y >= FOOTER_TOP) {
					return;
				}
				for (int i = 0; i < 2; ++i) {
					if (SDL_PointInRectFloat(&point, &cards[i])) {
						selection = i;
						activate = true;
					}
				}
			}
			if (hasCustom && Button(event, SDL_GAMEPAD_BUTTON_WEST, SDLK_Y) && Ask("Remove custom cover?", entry.title, "Remove")) {
				if (!File::Delete(Path(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png"))) {
					Message("Cover removal failed", entry.path.GetFilename());
				}
				InvalidateArtwork(entry);
				hasCustom = File::Exists(Path(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png"));
			}
			if (activate) {
				if (selection == 0) {
					DownloadArtwork(entry, false);
				} else {
					ImportCover(entry);
				}
				hasCustom = File::Exists(Path(std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png"));
				repeatDirection_ = 0;
				stickNavigation_.Reset();
				break;
			}
		}
		backdrop_();
		Footer(hasCustom ? "A  Select        Y  Remove        B  Back" : "A  Select        B  Back");
		Present();
	}
}

void Launcher::GameMenu(Entry &entry) {
	struct Item {
		const char *icon;
		SDL_Color color;
		std::string_view label;
		std::function<void()> open;
		std::string_view detail;
		std::optional<bool> on;
	};
	constexpr size_t tiles = 4;
	constexpr float gap = 18, large = 580, tileWidth = (WIDTH - MARGIN * 2 - large - gap * 2) / 2, tileHeight = (452 - gap) / 2, pillTop = 572;
	const bool isVsh = equalsNoCase(entry.path.GetFilename(), "vshmain.prx");
	bool deleted = false;
	int selection = 0;
	// The card, the tiles beside it, and the row below. The last one of that is on the right.
	auto build = [&] {
		const bool favorite = favorites_.count(entry.key) != 0;
		std::vector<Item> items{
			{"", INK, Tr("Launch"), [&] { LaunchFile(entry.path); }},
			{"I_QM_SETTINGS", BLUE, Tr("Game settings"), [&] { PerGameSettings(entry); }, Tr(entry.customConfig ? "This game" : "All games")},
			{"I_QM_STAR", ORANGE, Tr("Favorite"),
			 [&] {
				 if (!favorites_.erase(entry.key)) {
					 favorites_.insert(entry.key);
				 }
			 },
			 Tr(favorite ? "On" : "Off"), favorite},
			{"I_QM_IMAGE", VIOLET, Tr("Cover settings"), [&] { CoverSettings(entry); }},
		};
		if (isVsh) {
			items.push_back({"I_QM_PSP", GREEN, Tr("PSP firmware"), [&] { FirmwareSettings(); }});
		} else {
			items.push_back({"I_QM_CARD", GREEN, Tr("Manage installed content and savedata"), [&] { GameContent(entry); }});
			items.push_back({"I_QM_EDIT", INK, Tr("Rename"), [&] {
								 std::string title = entry.title;
								 if (Prompt("Rename game", &title) && !title.empty()) {
									 entry.title = title;
									 ini_.GetOrCreateSection("Aliases")->Set(entry.key, title);
								 }
							 }});
		}
#if !defined(__SWITCH2__)
		items.push_back({"I_QM_HOME", INK, Tr("Create HOME shortcut"), [&] { CreateShortcut(entry); }});
#endif
		items.push_back({"I_QM_BROOM", INK, Tr("Clear shader caches"), [&] {
							 if (!Ask("Clear shader caches?", entry.title) || !EnsureGameInfo(entry)) {
								 return;
							 }
							 bool cleared = true;
							 const std::string id = entry.id;
							 Busy(
								 "Clearing shader caches",
								 [&](const auto &) {
									 std::vector<File::FileInfo> files;
									 cleared = SwitchStorage::ListFolder(GetSysDirectory(DIRECTORY_APP_CACHE), &files);
									 for (const auto &file : files) {
										 if (!file.isDirectory && file.name.compare(0, id.size() + 1, id + ".") == 0) {
											 cleared = File::Delete(file.fullName) && cleared;
										 }
									 }
								 },
								 false);
							 if (!cleared) {
								 Message("Could not clear all shader caches", entry.title);
							 }
						 }});
		items.push_back({"I_QM_RESET", INK, Tr("Clear game settings"), [&] {
							 if (Ask("Clear game settings?", entry.title, "Clear") && EnsureGameInfo(entry)) {
								 g_Config.DeleteGameConfig(entry.id);
								 UpdateConfigBadge(&entry);
							 }
						 }});
		if (!isVsh) {
			items.push_back({"I_QM_DELETE", RED, Tr("Delete"), [&] {
								 if (!Ask("Permanently delete game?", entry.title, "Delete") || !EnsureGameInfo(entry, false)) {
									 return;
								 }
								 bool ok = false;
								 Busy("Deleting game", [&](const auto &) {
									 entry.info->DisposeFileLoader();
									 ok = entry.info->Delete() && !File::Exists(entry.path);
								 });
								 if (!ok) {
									 Message("Could not delete game", entry.path.ToVisualString());
								 }
								 deleted = ok;
								 SwitchLibrary::RequestScan();
							 }});
		}
		return items;
	};
	std::vector<Item> items = build();
	std::vector<SDL_FRect> rects;
	auto layout = [&] {
		rects = {{MARGIN, TOP, large, 452}};
		for (int i = 0; i < (int)tiles; ++i) {
			rects.push_back({MARGIN + large + gap + i % 2 * (tileWidth + gap), TOP + i / 2 * (tileHeight + gap), tileWidth, tileHeight});
		}
		// Labels that don't fit are only shown on the selected button. The last one, Delete, keeps its label the longest.
		const size_t first = tiles + 1;
		std::vector<float> widths;
		float total = -12, widest = 0;
		for (size_t i = first; i < items.size(); ++i) {
			widths.push_back(PillWidth(items[i].label));
			total += widths.back() + 12;
		}
		for (size_t n = 1; n <= widths.size() && total + widest > WIDTH - MARGIN * 2; ++n) {
			const size_t i = (widths.size() * 2 - 1 - n) % widths.size();
			widest = std::max(widest, widths[i] - 60);
			total -= widths[i] - 60;
			widths[i] = (int)(first + i) == selection ? widths[i] : 60;
		}
		float x = MARGIN;
		for (size_t i = 0; i < widths.size(); ++i) {
			const bool last = i + 1 == widths.size() && !isVsh;
			rects.push_back({last ? WIDTH - MARGIN - widths[i] : x, pillTop, widths[i], 60});
			x += widths[i] + 12;
		}
	};
	const Restore backdrop(backdrop_, std::function<void()>([&] {
		Background(PAGE_DIM);
		PageHeader(entry.title, isVsh ? "PSP XMB" : "Game menu");
		layout();
		GameCard(entry, rects[0], selection == 0, true);
		for (int i = 1; i < (int)items.size(); ++i) {
			const Item &item = items[i];
			if (i <= (int)tiles) {
				Tile(rects[i], item.icon, item.color, item.label, item.detail, item.on, selection == i);
			} else {
				Pill(rects[i], item.icon, item.label, item.color, selection == i);
			}
		}
	}));
	repeatDirection_ = 0;
	while (Frame() && !deleted) {
		items = build();
		layout();
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				Sound(-1);
				repeatDirection_ = 0;
				return;
			}
			if (const int direction = Navigate(event)) {
				const int next = NearestRect(rects, selection, direction);
				if (next != selection) {
					selection = next;
					Sound(0);
				}
			}
			bool activate = Confirm(event);
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const SDL_FPoint point{event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x,
									   event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y};
				if (point.y < TOP - 8 || point.y >= FOOTER_TOP) {
					return;
				}
				for (int i = 0; i < (int)rects.size(); ++i) {
					if (SDL_PointInRectFloat(&point, &rects[i])) {
						// The card has its own button.
						activate = i != 0 || SDL_PointInRectFloat(&point, &launchRect_);
						selection = i;
					}
				}
			}
			if (activate) {
				Sound(1);
				items[selection].open();
				stickNavigation_.Reset();
				repeatDirection_ = 0;
				break;
			}
		}
		if (deleted) {
			break;
		}
		backdrop_();
		Footer("A  Select        B  Back");
		Present();
	}
	repeatDirection_ = 0;
}

bool Launcher::DeleteTree(const Path &path, const std::atomic<bool> &cancel) {
	return !StorageParent(path).empty() && SwitchStorage::RemoveTree(path, &cancel);
}

bool Launcher::CopyTree(const Path &source, const Path &target, const std::atomic<bool> &cancel) {
	if (cancel || SameOrBelow(source, target)) {
		return false;
	}
	struct stat st {};
	if (lstat(source.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) {
		return false;
	}
	struct stat destinationStat {};
	if (lstat(target.c_str(), &destinationStat) == 0) {
		if (S_ISLNK(destinationStat.st_mode) || (st.st_ino && st.st_dev == destinationStat.st_dev && st.st_ino == destinationStat.st_ino)) {
			return false;
		}
	}
	if (S_ISDIR(st.st_mode)) {
		if (!File::CreateFullPath(target)) {
			return false;
		}
		std::vector<File::FileInfo> children;
		if (!SwitchStorage::ListFolder(source, &children, &cancel)) {
			return false;
		}
		for (const auto &child : children) {
			if (!CopyTree(child.fullName, target / child.name, cancel)) {
				return false;
			}
		}
		return true;
	}
	{
		std::lock_guard<std::mutex> lock(progressMutex_);
		progress_ = source.GetFilename();
	}
	if (!S_ISREG(st.st_mode)) {
		return false;
	}
	std::string temporaryName = target.ToString() + ".ppsspp-copy-XXXXXX";
	FILE *input = File::OpenCFile(source, "rb");
	if (!input) {
		return false;
	}
	const int temporaryFd = mkstemp(temporaryName.data());
	const Path temporary(temporaryName);
	FILE *output = temporaryFd >= 0 ? fdopen(temporaryFd, "wb") : nullptr;
	if (!output) {
		if (temporaryFd >= 0) {
			close(temporaryFd);
			File::Delete(temporary);
		}
		fclose(input);
		return false;
	}
	std::vector<uint8_t> bytes(1024 * 1024);
	bool ok = true;
	while (!cancel) {
		const size_t count = fread(bytes.data(), 1, bytes.size(), input);
		if (!count) {
			ok = !ferror(input);
			break;
		}
		if (fwrite(bytes.data(), 1, count, output) != count) {
			ok = false;
			break;
		}
		transferred_.fetch_add(count, std::memory_order_relaxed);
	}
	ok = fclose(output) == 0 && ok && !cancel;
	fclose(input);
	if (ok) {
		ok = SwitchStorage::RenameOver(temporary, target);
	}
	if (!ok) {
		File::Delete(temporary);
	}
	return ok;
}

void Launcher::Paste(const Path &directory) {
	if (clipboard_.empty()) {
		return;
	}
	const Path target = directory / clipboard_.GetFilename();
	if (SameOrBelow(clipboard_, target)) {
		Message("Cannot paste here", "Choose a different destination folder.");
		return;
	}
	if (File::Exists(target) && !Ask("Replace existing files?", target.ToVisualString())) {
		return;
	}
	bool ok = false;
	Busy(clipboardCut_ ? "Moving files" : "Copying files", [&](const auto &cancel) {
		if (clipboardCut_ && !File::Exists(target) && File::MoveIfFast(clipboard_, target)) {
			ok = true;
			return;
		}
		ok = CopyTree(clipboard_, target, cancel);
		if (ok && clipboardCut_) {
			ok = DeleteTree(clipboard_, cancel);
		}
	});
	if (!ok) {
		Message("Transfer incomplete",
				"Check the destination before retrying. The storage connection may have changed or the destination may be full.");
	}
	if (ok && clipboardCut_) {
		MoveLibraryState(clipboard_, target);
		clipboard_ = Path();
	}
	SwitchLibrary::RequestScan();
}

void Launcher::FileActions(const Path &path) {
	std::vector<std::string> labels;
	std::vector<std::function<void()>> actions;
	auto add = [&](const char *label, std::function<void()> action) {
		labels.emplace_back(Tr(label));
		actions.push_back(std::move(action));
	};
	// Not a whole SD card, drive or share
	const bool movable = !StorageParent(path).empty();
	if (File::IsDirectory(path)) {
		if (path.ToString() != "/") {
			add(GameFolderIndex(path) >= 0 ? "Remove from library" : "Add to game library", [&] { ToggleGameFolder(path); });
		}
	} else if (IsInstallable(path)) {
		add("Install", [&] { LaunchFile(path); });
	} else if (IsPlayable(path)) {
		add("Launch", [&] { LaunchFile(path); });
	}
	if (movable) {
		add("Copy", [&] {
			clipboard_ = path;
			clipboardCut_ = false;
			Message("Copied to clipboard", path.ToVisualString());
		});
		add("Cut", [&] {
			clipboard_ = path;
			clipboardCut_ = true;
			Message("Ready to move", "Browse to the destination folder, then choose Paste.");
		});
		add("Rename", [&] {
			std::string name = path.GetFilename();
			if (!Prompt("Rename", &name) || name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos) {
				return;
			}
			Path target = path.NavigateUp() / name;
			if (File::Exists(target) || !File::Rename(path, target)) {
				Message("Could not rename", "A file with that name may already exist, or the storage is read-only.");
			}
			if (File::Exists(target) && !File::Exists(path)) {
				MoveLibraryState(path, target);
			}
			SwitchLibrary::RequestScan();
		});
	}
	add("File information",
		[&] { Message(path.GetFilename(), path.ToVisualString() + "\n\n" + NiceSizeFormat(File::GetFileSize(path))); });
	if (movable) {
		add("Delete", [&] {
			if (Ask("Permanently delete?", path.ToVisualString(), "Delete")) {
				bool ok = false;
				Busy("Deleting files", [&](const auto &cancel) { ok = DeleteTree(path, cancel); });
				if (!ok) {
					Message("Delete incomplete", "Some files could not be removed.");
				}
				SwitchLibrary::RequestScan();
			}
		});
	}
	const int selected = Choose(path.GetFilename(), labels, -1);
	if (selected >= 0) {
		actions[selected]();
	}
}

void Launcher::FileManager(Path directory) { Browse(directory, false, false, true); }

void Launcher::EditShare(SwitchStorage::SmbShare share) {
	if (share.name.empty()) {
		share.name = "Network share";
	}
	if (share.id.empty()) {
		share.id = StringFromFormat("share_%08x", (unsigned)SDL_GetTicks());
	}
	const auto shown = [](const std::string &value) { return value.empty() ? std::string("Not set") : value; };
	while (Frame()) {
		const int selected = Rows("SMB share", [&] {
			return std::vector<Row>{
				{"Name", share.name, [&](int) { Prompt("Share name", &share.name); }},
				{"Server", shown(share.server), [&](int) { Prompt("Server address", &share.server); }},
				// The share, and a folder in it if one is wanted.
				{"Shared folder", shown(share.share + (share.path.empty() ? "" : "/" + share.path)),
				 [&](int) {
					 std::string folder = share.share + (share.path.empty() ? "" : "/" + share.path);
					 if (Prompt("Shared folder", &folder)) {
						 std::vector<std::string> parts;
						 SplitString(ReplaceAll(folder, "\\", "/"), '/', parts, true);
						 share.share = parts.empty() ? "" : parts[0];
						 share.path.clear();
						 for (size_t i = 1; i < parts.size(); ++i) {
							 share.path += (i > 1 ? "/" : "") + parts[i];
						 }
					 }
				 }},
				{"Username", shown(share.user), [&](int) { Prompt("Username", &share.user); }},
				{"Password", share.password.empty() ? "Not set" : "Configured", [&](int) { Prompt("Password", &share.password, true); }},
				{"Domain", shown(share.domain), [&](int) { Prompt("Domain", &share.domain); }},
				{"Connect at startup", Toggle{share.autoMount}, [&](int) { share.autoMount = !share.autoMount; }},
				// Not an action: it ends the page.
				{"Save share", ">"},
			};
		});
		if (selected < 0) {
			return;
		}
		std::string error;
		if (SwitchLibrary::SaveSmbShare(share, &error)) {
			ConnectShare(share);
			return;
		}
		Message("Could not save share", Tr(error));
	}
}

void Launcher::BatchCovers() {
	if (g_Config.sSteamGridDBAPIKey.empty() && !Prompt("SteamGridDB API key", &g_Config.sSteamGridDBAPIKey, true)) {
		return;
	}
	if (!Ask("Download missing covers?", "Search SteamGridDB for every game without a custom cover")) {
		return;
	}
	int failed = 0;
	SteamGridDBResult stopped = SteamGridDBResult::OK;
	std::vector<std::pair<std::string, std::string>> requests;
	std::set<std::string> downloaded;
	for (const Entry &entry : games_) {
		if (!entry.coverArt && !entry.vsh) {
			requests.emplace_back(entry.key, entry.title);
		}
	}
	Busy("Downloading covers", [&](const auto &cancel) {
		for (size_t i = 0; i < requests.size() && !cancel && stopped == SteamGridDBResult::OK; ++i) {
			const auto &[key, title] = requests[i];
			operationProgress_ = (float)i / requests.size();
			{
				std::lock_guard<std::mutex> lock(progressMutex_);
				progress_ = StringFromFormat("%zu / %zu  %s", i + 1, requests.size(), title.c_str());
			}
			std::vector<SteamGridDBGame> matches;
			std::vector<SteamGridDBArtwork> covers;
			std::vector<uint8_t> data;
			SteamGridDBResult result = SteamGridDB_Search(g_Config.sSteamGridDBAPIKey, title, &matches, &cancel);
			if (result == SteamGridDBResult::OK) {
				result = SteamGridDB_GetArtwork(g_Config.sSteamGridDBAPIKey, matches[0].id, false, &covers, &cancel);
			}
			if (result == SteamGridDBResult::OK) {
				result = SteamGridDB_DownloadImage(covers[0].url, &data, &cancel);
			}
			const Path target(std::string(ART_DIRECTORY) + "/" + key + ".cover.png");
			if (result == SteamGridDBResult::OK && ReplaceFile(target, std::string_view((const char *)data.data(), data.size()))) {
				downloaded.insert(key);
			} else if (result == SteamGridDBResult::Unauthorized || result == SteamGridDBResult::NetworkError) {
				// The others would fail as well
				stopped = result;
			} else if (result != SteamGridDBResult::Cancelled) {
				++failed;
			}
		}
	});
	for (Entry &entry : games_) {
		if (downloaded.count(entry.key)) {
			InvalidateArtwork(entry);
		}
	}
	if (stopped != SteamGridDBResult::OK) {
		Message("SteamGridDB", SteamGridDB_ResultMessage(stopped));
	}
	Message("Cover download finished", StringFromFormat(Tr("Downloaded: %d\nNot found or failed: %d").data(), (int)downloaded.size(), failed));
}

void Launcher::CaptureBinding(int key, bool replace, int index) {
	repeatDirection_ = 0;
	SDL_FlushEvents(SDL_EVENT_GAMEPAD_BUTTON_DOWN, SDL_EVENT_GAMEPAD_BUTTON_UP);
	KeyMap::MultiInputMapping captured;
	uint64_t padCancelAt = 0, keyboardCancelAt = 0;
	const uint64_t acceptAt = SDL_GetTicks() + 200;
	bool comboDisabled = false;
	const SDL_FRect cancel{WIDTH / 2 - 150.f, 454, 300, 56};
	auto inCancel = [&](float x, float y) { return x >= cancel.x && x < cancel.x + cancel.w && y >= cancel.y && y < cancel.y + cancel.h; };
	auto add = [&](InputMapping mapping) {
		if (!mapping.keyCode || (key == VIRTKEY_SPEED_ANALOG && !mapping.IsAxis()) || captured.mappings.contains(mapping)) {
			return;
		}
		if (!captured.empty() && !g_Config.bAllowMappingCombos) {
			comboDisabled = true;
			return;
		}
		if (captured.mappings.size() < captured.mappings.capacity()) {
			captured.mappings.push_back(mapping);
		}
	};
	auto save = [&] {
		if (captured.empty()) {
			return;
		}
		if (index >= 0) {
			KeyMap::ReplaceSingleKeyMapping(key, index, captured);
		} else {
			KeyMap::SetInputMapping(key, captured, replace);
		}
		KeyMap::UpdateNativeMenuKeys();
	};
	while (Frame()) {
		const uint64_t now = SDL_GetTicks();
		if ((padCancelAt && now - padCancelAt >= 1500) || (keyboardCancelAt && now - keyboardCancelAt >= 1500)) {
			return;
		}
		SDL_Event event{};
		while (SDL_PollEvent(&event)) {
			SDL_ConvertEventToRenderCoordinates(renderer_, &event);
			if (event.type == SDL_EVENT_QUIT) {
				running_ = false;
				return;
			}
			if (event.type == SDL_EVENT_GAMEPAD_ADDED) {
				pads_[event.gdevice.which] = SDL_OpenGamepad(event.gdevice.which);
			} else if (event.type == SDL_EVENT_GAMEPAD_REMOVED) {
				const auto it = pads_.find(event.gdevice.which);
				if (it != pads_.end()) {
					SDL_CloseGamepad(it->second);
					pads_.erase(it);
				}
				return;
			}
			if (event.type == SDL_EVENT_FINGER_UP && inCancel(event.tfinger.x, event.tfinger.y)) {
				return;
			}
			if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
				event.button.which == SDL_TOUCH_MOUSEID) {
				continue;
			}
			if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT &&
				inCancel(event.button.x, event.button.y)) {
				return;
			}
			if (SDL_GetTicks() < acceptAt) {
				continue;
			}
			InputMapping mapping;
			bool down = false, up = false;
			if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
				mapping = InputMapping(DEVICE_ID_PAD_0, SDLJoystick::getKeycodeForButton((SDL_GamepadButton)event.gbutton.button));
				down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
				up = !down;
				if (event.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) {
					padCancelAt = down ? SDL_GetTicks() : 0;
				}
			} else if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) && !event.key.repeat) {
				const auto found = KeyMapRawSDLtoNative.find(event.key.key);
				if (found != KeyMapRawSDLtoNative.end()) {
					mapping = InputMapping(DEVICE_ID_KEYBOARD, found->second);
				}
				down = event.type == SDL_EVENT_KEY_DOWN;
				up = !down;
				if (event.key.key == SDLK_ESCAPE) {
					keyboardCancelAt = down ? SDL_GetTicks() : 0;
				}
			} else if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
				int axis = event.gaxis.axis;
				if (axis == SDL_GAMEPAD_AXIS_RIGHTX) {
					axis = JOYSTICK_AXIS_Z;
				} else if (axis == SDL_GAMEPAD_AXIS_RIGHTY) {
					axis = JOYSTICK_AXIS_RZ;
				} else if (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
					axis = JOYSTICK_AXIS_LTRIGGER;
				} else if (axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
					axis = JOYSTICK_AXIS_RTRIGGER;
				}
				if (std::abs(event.gaxis.value) > 24575) {
					mapping = InputMapping(DEVICE_ID_PAD_0, axis, event.gaxis.value > 0 ? 1 : -1);
					down = true;
				} else if (std::abs(event.gaxis.value) < 11468 && (captured.mappings.contains(InputMapping(DEVICE_ID_PAD_0, axis, 1)) ||
																   captured.mappings.contains(InputMapping(DEVICE_ID_PAD_0, axis, -1)))) {
					save();
					return;
				}
			} else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				int button = 0;
				switch (event.button.button) {
				case SDL_BUTTON_LEFT:
					button = NKCODE_EXT_MOUSEBUTTON_1;
					break;
				case SDL_BUTTON_RIGHT:
					button = NKCODE_EXT_MOUSEBUTTON_2;
					break;
				case SDL_BUTTON_MIDDLE:
					button = NKCODE_EXT_MOUSEBUTTON_3;
					break;
				case SDL_BUTTON_X1:
					button = NKCODE_EXT_MOUSEBUTTON_4;
					break;
				case SDL_BUTTON_X2:
					button = NKCODE_EXT_MOUSEBUTTON_5;
					break;
				}
				mapping = InputMapping(DEVICE_ID_MOUSE, button);
				down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
				up = !down;
			} else if (event.type == SDL_EVENT_MOUSE_WHEEL && event.wheel.y != 0) {
				const float direction = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
				add(InputMapping(DEVICE_ID_MOUSE, direction > 0 ? NKCODE_EXT_MOUSEWHEEL_UP : NKCODE_EXT_MOUSEWHEEL_DOWN));
				if (!captured.empty()) {
					save();
					return;
				}
			}
			if (down) {
				add(mapping);
			}
			if (up && captured.mappings.contains(mapping)) {
				save();
				return;
			}
		}
		const SDL_FRect box = Popup(WIDTH - 360, 340);
		auto line = [&](float y, UiText value, int size, SDL_Color color, bool strong = false) {
			Line({box.x + 30, box.y + y, box.w - 60, size * 1.6f}, value, size, color, 0, true, strong);
		};
		line(26, GetI18NCategory(I18NCat::MAPPABLECONTROLS)->T(KeyMap::GetPspButtonName(key)), 28, INK, true);
		line(84, key == VIRTKEY_SPEED_ANALOG ? "Move a stick / trigger" : "Press a button or move a stick / trigger", 21, SOFT);
		line(126, BindingName(captured), 24, ACCENT);
		line(172, "Hold controls together, then release to save", 18, SOFT);
		if (comboDisabled) {
			line(208, "Combo mappings are not enabled", 18, ORANGE);
		}
		Round(cancel.x, cancel.y, cancel.w, cancel.h, 14, {255, 255, 255, 20});
		Line(cancel, "Cancel", 20, INK, 0);
		Footer("Hold Minus / Escape  Cancel");
		Present();
	}
}

void Launcher::AnalogCalibration() {
	static const char *const shapeNames[] = {"Circle", "Square", "Cross"};
	static const char *const curveNames[] = {"Linear", "Aggressive", "Relaxed", "Wide"};
	Rows("Calibrate analog stick", [&] {
		const int shape = std::clamp(g_Config.iAnalogDeadzoneShape, 0, 2);
		const int curve = std::clamp(g_Config.iAnalogResponseCurve, 0, 3);
		std::vector<Row> rows{
			{"Deadzone radius", Stepped(StringFromFormat("%.0f%%", g_Config.fAnalogDeadzone * 100.f)),
			 [&](int d) {
				 if (d == 0) {
					 Number("Deadzone radius", &g_Config.fAnalogDeadzone, 0.0f, 0.95f, 0.01f,
						    Config::GetDefaultValueFloat(&g_Config.fAnalogDeadzone),
							[](float v) { return StringFromFormat("%.0f%%", v * 100.f); });
				 } else {
					 g_Config.fAnalogDeadzone = std::clamp(g_Config.fAnalogDeadzone + d * 0.01f, 0.0f, 0.95f);
				 }
			 },
			 ResetTo(&g_Config.fAnalogDeadzone)},
		};
		rows.push_back({"Sensitivity", Stepped(StringFromFormat("%.2fx", g_Config.fAnalogSensitivity)),
						[&](int d) {
							if (d == 0) {
								Number("Sensitivity", &g_Config.fAnalogSensitivity, 0.10f, 3.00f, 0.05f,
									   Config::GetDefaultValueFloat(&g_Config.fAnalogSensitivity),
									   [](float v) { return StringFromFormat("%.2fx", v); });
							} else {
								g_Config.fAnalogSensitivity = std::clamp(g_Config.fAnalogSensitivity + d * 0.05f, 0.10f, 3.00f);
							}
						},
						ResetTo(&g_Config.fAnalogSensitivity)});
		rows.push_back({"Deadzone shape", Stepped(shapeNames[shape]),
						[&, shape](int d) {
							if (d == 0) {
								std::vector<std::string> choices;
								for (const char *name : shapeNames) {
									choices.emplace_back(Tr(name));
								}
								const int picked = Choose("Deadzone shape", choices, shape);
								if (picked >= 0) {
									g_Config.iAnalogDeadzoneShape = picked;
								}
							} else {
								g_Config.iAnalogDeadzoneShape = (shape + (d < 0 ? 2 : 1)) % 3;
							}
						},
						ResetTo(&g_Config.iAnalogDeadzoneShape)});
		if (shape == 2) {
			rows.push_back({"Axial anti-deadzone", Stepped(StringFromFormat("%.0f%%", g_Config.fAnalogAxialDeadzone * 100.f)),
							[&](int d) {
								if (d == 0) {
									Number("Axial anti-deadzone", &g_Config.fAnalogAxialDeadzone, 0.0f, 0.50f, 0.01f,
										   Config::GetDefaultValueFloat(&g_Config.fAnalogAxialDeadzone),
										   [](float v) { return StringFromFormat("%.0f%%", v * 100.f); });
								} else {
									g_Config.fAnalogAxialDeadzone = std::clamp(g_Config.fAnalogAxialDeadzone + d * 0.01f, 0.0f, 0.50f);
								}
							},
							ResetTo(&g_Config.fAnalogAxialDeadzone)});
		}
		rows.push_back({"Low end radius", Stepped(StringFromFormat("%.0f%%", g_Config.fAnalogInverseDeadzone * 100.f)),
						[&](int d) {
							if (d == 0) {
								Number("Low end radius", &g_Config.fAnalogInverseDeadzone, 0.0f, 0.50f, 0.01f,
									   Config::GetDefaultValueFloat(&g_Config.fAnalogInverseDeadzone),
									   [](float v) { return StringFromFormat("%.0f%%", v * 100.f); });
							} else {
								g_Config.fAnalogInverseDeadzone = std::clamp(g_Config.fAnalogInverseDeadzone + d * 0.01f, 0.0f, 0.50f);
							}
						},
						ResetTo(&g_Config.fAnalogInverseDeadzone)});
		rows.push_back({"Response curve", Stepped(curveNames[curve]),
						[&, curve](int d) {
							if (d == 0) {
								std::vector<std::string> choices;
								for (const char *name : curveNames) {
									choices.emplace_back(Tr(name));
								}
								const int picked = Choose("Response curve", choices, curve);
								if (picked >= 0) {
									g_Config.iAnalogResponseCurve = picked;
								}
							} else {
								g_Config.iAnalogResponseCurve = (curve + (d < 0 ? 3 : 1)) % 4;
							}
						},
						ResetTo(&g_Config.iAnalogResponseCurve)});
		if (shape != 0) {
			rows.push_back({"Circular stick input", Toggle{g_Config.bAnalogIsCircular},
							[&](int) { g_Config.bAnalogIsCircular = !g_Config.bAnalogIsCircular; },
							ResetTo(&g_Config.bAnalogIsCircular)});
		}
		rows.push_back({"Reset to defaults", ">", [&](int) {
							for (float *value : {&g_Config.fAnalogDeadzone, &g_Config.fAnalogAxialDeadzone, &g_Config.fAnalogInverseDeadzone,
												 &g_Config.fAnalogSensitivity}) {
								Config::RestoreSettingToDefault(value);
							}
							Config::RestoreSettingToDefault(&g_Config.iAnalogDeadzoneShape);
							Config::RestoreSettingToDefault(&g_Config.iAnalogResponseCurve);
							Config::RestoreSettingToDefault(&g_Config.bAnalogIsCircular);
						}});
		return rows;
	});
}

void Launcher::TiltSettings() {
	Rows("Gyro / Tilt controls", [&] {
		const int typeCount = (int)g_numTiltTypes;
		const int currentType = std::clamp(g_Config.iTiltInputType, 0, typeCount - 1);
		auto co = GetI18NCategory(I18NCat::CONTROLS);
		std::vector<Row> rows{
			{"Tilt control", Toggle{g_Config.bTiltInputEnabled},
			 [&](int) { g_Config.bTiltInputEnabled = !g_Config.bTiltInputEnabled; },
			 ResetTo(&g_Config.bTiltInputEnabled)},
		};
		if (!g_Config.bTiltInputEnabled) {
			return rows;
		}
		rows.push_back({"Tilt Input Type", Stepped(std::string(co->T(g_tiltTypes[currentType]))),
						[&, currentType, typeCount, co](int d) {
							if (d == 0) {
								std::vector<std::string> choices;
								for (int i = 0; i < typeCount; ++i) {
									choices.emplace_back(co->T(g_tiltTypes[i]));
								}
								const int picked = Choose("Tilt Input Type", choices, currentType);
								if (picked >= 0) {
									g_Config.iTiltInputType = picked;
								}
							} else {
								g_Config.iTiltInputType = (currentType + (d < 0 ? typeCount - 1 : 1)) % typeCount;
							}
						},
						ResetTo(&g_Config.iTiltInputType)});
		rows.push_back({"Use gyroscope", Toggle{g_Config.bTiltUseGyro},
						[&](int) { g_Config.bTiltUseGyro = !g_Config.bTiltUseGyro; },
						ResetTo(&g_Config.bTiltUseGyro)});
		if (TiltTypeIsAnalog(g_Config.iTiltInputType)) {
			rows.push_back({"Deadzone radius", Stepped(StringFromFormat("%.0f%%", g_Config.fTiltAnalogDeadzoneRadius * 100.f)),
							[&](int d) {
								if (d == 0) {
									Number("Deadzone radius", &g_Config.fTiltAnalogDeadzoneRadius, 0.0f, 0.95f, 0.01f,
										   Config::GetDefaultValueFloat(&g_Config.fTiltAnalogDeadzoneRadius),
										   [](float v) { return StringFromFormat("%.0f%%", v * 100.f); });
								} else {
									g_Config.fTiltAnalogDeadzoneRadius =
										std::clamp(g_Config.fTiltAnalogDeadzoneRadius + d * 0.01f, 0.0f, 0.95f);
								}
							},
							ResetTo(&g_Config.fTiltAnalogDeadzoneRadius)});
			rows.push_back({"Low end radius", Stepped(StringFromFormat("%.0f%%", g_Config.fTiltInverseDeadzone * 100.f)),
							[&](int d) {
								if (d == 0) {
									Number("Low end radius", &g_Config.fTiltInverseDeadzone, 0.0f, 0.50f, 0.01f,
										   Config::GetDefaultValueFloat(&g_Config.fTiltInverseDeadzone),
										   [](float v) { return StringFromFormat("%.0f%%", v * 100.f); });
								} else {
									g_Config.fTiltInverseDeadzone = std::clamp(g_Config.fTiltInverseDeadzone + d * 0.01f, 0.0f, 0.50f);
								}
							},
							ResetTo(&g_Config.fTiltInverseDeadzone)});
			rows.push_back({"Circular deadzone", Toggle{g_Config.bTiltCircularDeadzone},
							[&](int) { g_Config.bTiltCircularDeadzone = !g_Config.bTiltCircularDeadzone; },
							ResetTo(&g_Config.bTiltCircularDeadzone)});
		}
		rows.push_back({"Tilt Sensitivity along X axis", Stepped(StringFromFormat("%d%%", g_Config.iTiltSensitivityX)),
						[&](int d) {
							if (d == 0) {
								float next = (float)g_Config.iTiltSensitivityX;
								if (Number("Tilt Sensitivity along X axis", &next, 10.f, 200.f, 5.f,
										   (float)Config::GetDefaultValueInt(&g_Config.iTiltSensitivityX),
										   [](float v) { return StringFromFormat("%.0f%%", v); })) {
									g_Config.iTiltSensitivityX = (int)std::round(next);
								}
							} else {
								g_Config.iTiltSensitivityX = std::clamp(g_Config.iTiltSensitivityX + d * 5, 10, 200);
							}
						},
						ResetTo(&g_Config.iTiltSensitivityX)});
		rows.push_back({"Tilt Sensitivity along Y axis", Stepped(StringFromFormat("%d%%", g_Config.iTiltSensitivityY)),
						[&](int d) {
							if (d == 0) {
								float next = (float)g_Config.iTiltSensitivityY;
								if (Number("Tilt Sensitivity along Y axis", &next, 10.f, 200.f, 5.f,
										   (float)Config::GetDefaultValueInt(&g_Config.iTiltSensitivityY),
										   [](float v) { return StringFromFormat("%.0f%%", v); })) {
									g_Config.iTiltSensitivityY = (int)std::round(next);
								}
							} else {
								g_Config.iTiltSensitivityY = std::clamp(g_Config.iTiltSensitivityY + d * 5, 10, 200);
							}
						},
						ResetTo(&g_Config.iTiltSensitivityY)});
		rows.push_back({"Invert Tilt along X axis", Toggle{g_Config.bInvertTiltX},
						[&](int) { g_Config.bInvertTiltX = !g_Config.bInvertTiltX; },
						ResetTo(&g_Config.bInvertTiltX)});
		rows.push_back({"Invert Tilt along Y axis", Toggle{g_Config.bInvertTiltY},
						[&](int) { g_Config.bInvertTiltY = !g_Config.bInvertTiltY; },
						ResetTo(&g_Config.bInvertTiltY)});
		rows.push_back({"Reset tilt calibration", ">", [&](int) {
							g_Config.fTiltBaseAngleY = 0.0f;
							Message("Tilt calibration reset", "Base angle has been reset to neutral.");
						}});
		return rows;
	});
}

void Launcher::Controls(Entry *entry) {
	auto bindings = [&](int key) {
		Rows(KeyMap::GetPspButtonName(key), [&] {
			std::vector<Row> rows{{"Replace binding", ">", [&](int) { CaptureBinding(key, true); }},
								  {"Add binding", ">", [&](int) { CaptureBinding(key, false); }},
								  {"Clear bindings", ">", [key](int) {
									   KeyMap::SetInputMapping(key, {}, true);
									   KeyMap::UpdateNativeMenuKeys();
								   }}};
			std::vector<KeyMap::MultiInputMapping> current;
			KeyMap::InputMappingsFromPspButton(key, &current, false);
			for (size_t i = 0; i < current.size(); ++i) {
				rows.push_back({BindingName(current[i]), ">", [&, i](int) {
									const int action = Rows("Binding", [] { return std::vector<Row>{{"Change", ">"}, {"Delete", ">"}}; });
									if (action == 0) {
										CaptureBinding(key, false, (int)i);
									} else if (action == 1) {
										KeyMap::DeleteNthMapping(key, (int)i);
										KeyMap::UpdateNativeMenuKeys();
									}
								}});
			}
			return rows;
		});
	};
	auto mappingRows = [&](const std::vector<int> &keys) {
		std::vector<Row> rows;
		for (int key : keys) {
			std::vector<KeyMap::MultiInputMapping> current;
			KeyMap::InputMappingsFromPspButton(key, &current, false);
			std::string value;
			for (const auto &mapping : current) {
				if (!value.empty()) {
					value += " / ";
				}
				value += BindingName(mapping);
			}
			rows.push_back({GetI18NCategory(I18NCat::MAPPABLECONTROLS)->T(KeyMap::GetPspButtonName(key)),
							value.empty() ? std::string(Tr("Unmapped")) : value, [&, key](int) { CaptureBinding(key, true); },
							[key] {
								KeyMap::SetInputMapping(key, {}, true);
								KeyMap::UpdateNativeMenuKeys();
							}});
		}
		return rows;
	};
	const std::vector<int> buttons{CTRL_CROSS,
								   CTRL_CIRCLE,
								   CTRL_SQUARE,
								   CTRL_TRIANGLE,
								   CTRL_LTRIGGER,
								   CTRL_RTRIGGER,
								   CTRL_UP,
								   CTRL_DOWN,
								   CTRL_LEFT,
								   CTRL_RIGHT,
								   CTRL_START,
								   CTRL_SELECT,
								   CTRL_HOME,
								   VIRTKEY_AXIS_Y_MAX,
								   VIRTKEY_AXIS_Y_MIN,
								   VIRTKEY_AXIS_X_MIN,
								   VIRTKEY_AXIS_X_MAX,
								   VIRTKEY_AXIS_RIGHT_Y_MAX,
								   VIRTKEY_AXIS_RIGHT_Y_MIN,
								   VIRTKEY_AXIS_RIGHT_X_MIN,
								   VIRTKEY_AXIS_RIGHT_X_MAX};
	RowPage page;
	page.horizontalChanges = false;
	page.hints = "A  Assign        X  Bindings        Y  Clear        B  Back";
	page.firstSection = "Controller";
	page.secondSection = "PSP controls";
	page.sectionStart = 5;
	page.input = [&](int selected, const SDL_Event &event) {
		if (selected >= page.sectionStart && Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
			bindings(buttons[selected - page.sectionStart]);
			return true;
		}
		return false;
	};
	Rows(
		"Controller / Input",
		[&] {
			std::vector<Row> rows{
				{"Emulator shortcuts", ">",
				 [&](int) {
					 const std::vector<int> shortcuts{
						 VIRTKEY_PAUSE,		  VIRTKEY_FASTFORWARD, VIRTKEY_SPEED_ANALOG,   VIRTKEY_SPEED_TOGGLE,	VIRTKEY_SAVE_STATE,
						 VIRTKEY_LOAD_STATE,  VIRTKEY_NEXT_SLOT,   VIRTKEY_PREVIOUS_SLOT,  VIRTKEY_REWIND,			VIRTKEY_SCREENSHOT,
						 VIRTKEY_MUTE_TOGGLE, VIRTKEY_RAPID_FIRE,  VIRTKEY_ANALOG_LIGHTLY, VIRTKEY_AXIS_SWAP_TOGGLE};
					 RowPage shortcutPage;
					 shortcutPage.horizontalChanges = false;
					 shortcutPage.hints = page.hints;
					 shortcutPage.input = [&](int selected, const SDL_Event &event) {
						 if (Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_X)) {
							 bindings(shortcuts[selected]);
							 return true;
						 }
						 return false;
					 };
					 Rows("Emulator shortcuts", [&] { return mappingRows(shortcuts); }, -1, shortcutPage);
				 }},
				{"Controller profiles", ">", [&](int) { ControllerProfiles(); }},
				{"Calibrate analog stick", ">", [&](int) { AnalogCalibration(); }},
				{"Gyro / Tilt controls", ">", [&](int) { TiltSettings(); }},
				{"Input options", ">",
				 [&](int) {
					 Rows("Input options", [&] {
						 return std::vector<Row>{
							 {"Analog trigger threshold", StringFromFormat("%.0f%%", g_Config.fAnalogTriggerThreshold * 100),
							  [&](int) { Number("Analog trigger threshold", &g_Config.fAnalogTriggerThreshold, .05f, 1, .05f, .75f); }},
							 {"Analog stick threshold", StringFromFormat("%.0f%%", g_Config.fAnalogStickThreshold * 100),
							  [&](int) { Number("Analog stick threshold", &g_Config.fAnalogStickThreshold, .05f, 1, .05f, .75f); }},
							 {"Analog Limiter", StringFromFormat("%.0f%%", g_Config.fAnalogLimiterDeadzone * 100),
							  [&](int) { Number("Analog Limiter", &g_Config.fAnalogLimiterDeadzone, 0, 1, .05f, .6f); }},
							 {"Right stick maps to face buttons", Toggle{g_Config.bRightStickFaceButtons},
							  [&](int) { g_Config.bRightStickFaceButtons = !g_Config.bRightStickFaceButtons; }},
							 {"Allow combo mappings", Toggle{g_Config.bAllowMappingCombos},
							  [&](int) { g_Config.bAllowMappingCombos = !g_Config.bAllowMappingCombos; }},
							 {"Strict combo input order", Toggle{g_Config.bStrictComboOrder},
							  [&](int) { g_Config.bStrictComboOrder = !g_Config.bStrictComboOrder; }},
#if defined(__SWITCH2__)
							 // Minus on a game: another console plays it too (Shared), or alone (Guest only)
							 {"GameShare player", Stepped(g_Config.iSwitchGameSharePlayer == 1 ? "Guest only" : "Shared"),
							  [&](int) { g_Config.iSwitchGameSharePlayer = g_Config.iSwitchGameSharePlayer == 1 ? 0 : 1; }},
#endif
							 {"Restore default mapping", ">",
							  [&](int) {
								  if (Ask("Restore controls?", "Replace the current controller bindings", "Reset")) {
									  KeyMap::RestoreDefault();
									  KeyMap::UpdateNativeMenuKeys();
								  }
							  }},
						 };
					 });
				 }},
			};
			auto mapped = mappingRows(buttons);
			rows.insert(rows.end(), mapped.begin(), mapped.end());
			return rows;
		},
		-1, page);
}

void Launcher::PerGameSettings(Entry &entry) {
	if (!EnsureGameInfo(entry)) {
		return;
	}
	// Null while the settings of all games are shown.
	const auto game = [&] { return rail_->ownSettings ? &entry : nullptr; };
	Rail rail;
	rail.entry = &entry;
	rail.categories = {
		{"I_QM_SYSTEM", "CPU / Emulation", [&] { ConfigSettings("CPU", game()); }},
		{"I_QM_DISPLAY", "Graphics", [&] { ConfigSettings("Graphics", game()); }},
		{"I_QM_FRAMES", "Frame Generation", [&] { FrameGeneration(game()); }},
		{"I_QM_PAD", "Controller / Input", [&] { Controls(game()); }},
		{"I_QM_SOUND", "Audio", [&] { ConfigSettings("Sound", game()); }},
		{"I_QM_CHEATS", "Cheats", [&] { Cheats(entry); }},
		{"I_QM_IMAGE", "Texture packs", [&] { TexturePacks(entry); }},
		{"I_QM_PSP", "PSP system", [&] { ConfigSettings("SystemParam", game()); }},
		{"I_QM_NETWORK", "Networking", [&] { ConfigSettings("Network", game()); }},
		{"I_QM_CUP", "RetroAchievements", [&] { AchievementSettings(game()); }},
	};
	SettingsPages(std::move(rail));
}

// Opens a game's own settings, making them if it has none. False if that failed.
// They can be open already, and stay open until the last EndGameConfig.
bool Launcher::BeginGameConfig(Entry &entry) {
	if (gameConfig_.users) {
		++gameConfig_.users;
		return true;
	}
	g_Config.Save("SwitchLauncher::BeforeGameSettings");
	const bool isNew = !g_Config.HasGameConfig(entry.id);
	if (isNew) {
		// Saved at once: loading an empty file resets the controls and the shaders
		g_Config.CreateGameConfig(entry.id);
		g_Config.SaveGameConfig(entry.id, entry.title);
	}
	if (!g_Config.LoadGameConfig(entry.id)) {
		if (g_Config.IsGameSpecific()) {
			g_Config.UnloadGameConfig();
		}
		Message("Could not open game settings", "Check available storage and the permissions of the PSP configuration folder.");
		return false;
	}
	gameConfig_ = {1, isNew, SettingsText(true), SettingsText(false)};
	return true;
}

// Saves and closes them. New ones are only kept if something changed, so a look at them doesn't make any.
void Launcher::EndGameConfig(Entry &entry) {
	if (--gameConfig_.users) {
		return;
	}
	const bool keep = !gameConfig_.isNew || gameConfig_.gameSettings != SettingsText(true);
	if (gameConfig_.allSettings != SettingsText(false)) {
		g_Config.Save("SwitchLauncher::GameSettings");
	}
	gameConfig_ = {};
	g_Config.UnloadGameConfig();
	if (!keep) {
		g_Config.DeleteGameConfig(entry.id);
	}
	UpdateConfigBadge(&entry);
}

void Launcher::ControllerProfiles() {
	const Path directory("/switch/ppsspp-nx/controller-profiles");
	File::CreateFullPath(directory);
	Rows("Controller profiles", [&] {
		std::vector<Row> rows{{"Save current profile", ">", [&](int) {
								   std::string name;
								   if (!Prompt("Profile name", &name) || name.empty() || name.find_first_of("/\\:") != std::string::npos ||
									   name == "." || name == "..") {
									   return;
								   }
								   const Path target = directory / (name + ".ini");
								   if (File::Exists(target) && !Ask("Replace controller profile?", name)) {
									   return;
								   }
								   IniFile profile;
								   KeyMap::SaveToIni(profile);
								   if (!profile.Save(target)) {
									   Message("Could not save controller profile", name);
								   }
							   }}};
		std::vector<File::FileInfo> files;
		File::GetFilesInDir(directory, &files, "ini:");
		for (const auto &file : files) {
			if (file.isDirectory) {
				continue;
			}
			rows.push_back({file.name, ">", [&, file](int) {
								const int action =
									Rows(file.name, [] { return std::vector<Row>{{"Load profile", ">"}, {"Delete profile", ">"}}; });
								if (action == 0) {
									IniFile profile;
									if (profile.Load(file.fullName)) {
										KeyMap::LoadFromIni(profile);
									}
								} else if (action == 1 && Ask("Delete controller profile?", file.name, "Delete")) {
									File::Delete(file.fullName);
								}
							}});
		}
		return rows;
	});
}

void Launcher::Cheats(Entry &entry) {
	if (!EnsureGameInfo(entry)) {
		return;
	}
	if (!BeginGameConfig(entry)) {
		return;
	}
	CWCheatEngine engine(entry.id);
	engine.CreateCheatFile();
	std::vector<std::string> errors;
	auto cheats = engine.FileInfo(&errors);
	Rows("Cheats", [&] {
		std::vector<Row> rows{
			{"Enable cheats", Toggle{g_Config.bEnableCheats},
			 [&](int) {
				 g_Config.bEnableCheats = !g_Config.bEnableCheats;
				 g_Config.bReloadCheats = true;
			 }},
			{"Cheat database", ">",
			 [&](int) {
				 EditCheats(entry);
				 errors.clear();
				 cheats = engine.FileInfo(&errors);
			 }},
		};
		for (const CheatFileInfo &cheat : cheats) {
			std::string_view title;
			if (cheat.IsTitle(&title) || cheat.IsPostComment(&title)) {
				continue;
			}
			rows.push_back({cheat.name, Toggle{cheat.enabled}, [&, cheat](int) {
								std::string data;
								if (!File::ReadBinaryFileToString(engine.CheatFilename(), &data)) {
									return;
								}
								size_t offset = 0;
								for (int line = 1; line < cheat.lineNum; ++line) {
									size_t next = data.find('\n', offset);
									if (next == std::string::npos) {
										return;
									}
									offset = next + 1;
								}
								const size_t end = data.find('\n', offset);
								const size_t definition = data.find("_C", offset);
								if (definition == std::string::npos || (end != std::string::npos && definition >= end) ||
									definition + 4 > data.size() || data.compare(definition + 4, cheat.name.size(), cheat.name) != 0) {
									return;
								}
								data[definition + 2] = cheat.enabled ? '0' : '1';
								if (!ReplaceFile(engine.CheatFilename(), data)) {
									Message("Could not save cheat", cheat.name);
								}
								g_Config.bReloadCheats = true;
								errors.clear();
								cheats = engine.FileInfo(&errors);
							}});
		}
		if (!errors.empty()) {
			rows.push_back({"Cheat file errors", StringFromInt((int)errors.size()), [&, errors](int) {
								std::string text;
								for (const std::string &error : errors) {
									text += error + "\n";
								}
								Message("Cheat file errors", text);
							}});
		}
		return rows;
	});
	EndGameConfig(entry);
}

void Launcher::Savedata(Entry *entry) {
	Cards("Savedata manager", [&] {
		std::vector<Card> cards;
		std::vector<Row> tools{
			{"Import savedata folder", ">",
			 [&](int) {
				 std::string selected = Browse(Path(), true);
				 if (selected.empty()) {
					 return;
				 }
				 Path source(selected);
				 if (!source.CanNavigateUp() || !File::Exists(source / "PARAM.SFO")) {
					 Message("Select a savedata folder", "Choose the folder containing PARAM.SFO and the game's save files.");
					 return;
				 }
				 Path target = GetSysDirectory(DIRECTORY_SAVEDATA) / source.GetFilename();
				 if (File::Exists(target) && !Ask("Replace existing savedata?", target.GetFilename())) {
					 return;
				 }
				 bool ok = false;
				 Busy("Importing savedata", [&](const auto &cancel) { ok = CopyTree(source, target, cancel); });
				 if (!ok) {
					 Message("Import incomplete", "Check the selected folder and available storage.");
				 }
			 }},
			{"Save states", ">", [&](int) { Savestates(entry); }},
		};
		std::vector<Path> directories;
		if (entry) {
			std::lock_guard<std::mutex> guard(entry->info->lock);
			directories = entry->info->GetSaveDataDirectories();
		} else {
			for (const auto &file : FolderEntries(GetSysDirectory(DIRECTORY_SAVEDATA))) {
				if (file.isDirectory) {
					directories.push_back(file.fullName);
				}
			}
		}
		for (const Path &directory : directories) {
			Card card;
			card.icon.path = directory;
			card.icon.key = "savedata-" + ArtKey(directory);
			card.icon.info =
				g_gameInfoCache->GetInfo(nullptr, directory, GameInfoFlags::PARAM_SFO | GameInfoFlags::SIZE | GameInfoFlags::ICON);
			card.title = card.icon.info->GetTitle();
			if (card.title.empty()) {
				card.title = directory.GetFilename();
			}
			card.subtitle = directory.GetFilename();
			if (card.icon.info->Ready(GameInfoFlags::PARAM_SFO | GameInfoFlags::SIZE)) {
				std::lock_guard<std::mutex> guard(card.icon.info->lock);
				const auto &sfo = card.icon.info->GetParamSFO();
				card.subtitle = SanitizeString(sfo.GetValueString("SAVEDATA_TITLE"), StringRestriction::NoLineBreaksOrSpecials);
				card.description = SanitizeString(sfo.GetValueString("SAVEDATA_DETAIL"), StringRestriction::ConvertToUnixEndings);
				card.metadata =
					NiceSizeFormat(card.icon.info->gameSizeOnDisk) + "  |  " + card.icon.info->GetMTime() + "\n" + directory.GetFilename();
			}
			card.open = [&, directory] {
				const int action = Rows(directory.GetFilename(), [] {
					return std::vector<Row>{{"Browse files", ">"}, {"Export / back up", ">"}, {"Delete savedata", ">"}};
				});
				if (action == 0) {
					FileManager(directory);
				} else if (action == 1) {
					std::string selected = Browse(Path(), true);
					if (selected.empty()) {
						return;
					}
					Path target = Path(selected) / directory.GetFilename();
					if (File::Exists(target) && !Ask("Replace savedata backup?", target.GetFilename())) {
						return;
					}
					bool ok = false;
					Busy("Exporting savedata", [&](const auto &cancel) { ok = CopyTree(directory, target, cancel); });
					if (!ok) {
						Message("Export incomplete", "Check the destination and available storage.");
					}
				} else if (action == 2 && Ask("Permanently delete savedata?", directory.GetFilename(), "Delete")) {
					bool ok = false;
					Busy("Deleting savedata", [&](const auto &cancel) { ok = DeleteTree(directory, cancel); });
					if (!ok) {
						Message("Delete incomplete", directory.GetFilename());
					}
				}
			};
			cards.push_back(std::move(card));
		}
		Card management;
		management.title = Tr("Import / savestates");
		management.subtitle = Tr("Savedata manager");
		management.description = Tr("Import a PSP savedata folder or manage emulator savestates.");
		management.open = [&, tools] { Rows("Savedata manager", [&] { return tools; }); };
		cards.push_back(std::move(management));
		return cards;
	});
}

void Launcher::GameContent(Entry &entry) {
	Rows("Manage game",
		 [&] {
			 return std::vector<Row>{
				 {"Savedata / install data", ">", [&](int) { Savedata(&entry); }},
				 {"Compress / extract game", ">", [&](int) { Compression(entry); }},
				 {"Texture packs", ">", [&](int) { TexturePacks(entry); }},
				 {"Game information", ">", [&](int) { GameInformation(entry); }},
			 };
		 },
		 -1, {&entry});
}

#if !defined(__SWITCH2__)
// (kaiHEN only starts homebrew from its loader on the Switch 2)
bool Launcher::PickShortcutIcon(Entry &entry, std::string *path) {
	std::vector<SteamGridDBArtwork> icons;
	auto localFile = [&] {
		std::string selected = Browse(entry.path.NavigateUp(), false, true);
		if (selected.empty()) {
			return false;
		}
		*path = std::move(selected);
		return true;
	};
	auto info = InfoNow(entry.path, GameInfoFlags::ICON);
	const Path embedded = GetSysDirectory(DIRECTORY_APP_CACHE) / (entry.key + ".shortcut-icon.png");
	const std::string cover = std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png";
	Busy(
		"Reading game icon",
		[&](const auto &) {
			info->WaitUntilReady(GameInfoFlags::ICON);
			std::string data;
			{
				std::lock_guard<std::mutex> guard(info->lock);
				data = info->icon.data;
			}
			if (!data.empty() && File::WriteDataToFile(false, data.data(), data.size(), embedded)) {
				icons.push_back({embedded.ToString(), {}, 144, 80});
			}
			if (File::Exists(Path(cover))) {
				icons.push_back({cover, {}, 0, 0});
			}
		},
		false);
	if (!g_Config.sSteamGridDBAPIKey.empty()) {
		const std::string query = entry.title;
		if (!Busy("Fetching icons", [&](const auto &cancel) {
				std::vector<SteamGridDBGame> matches;
				std::vector<SteamGridDBArtwork> online;
				if (SteamGridDB_Search(g_Config.sSteamGridDBAPIKey, query, &matches, &cancel) == SteamGridDBResult::OK &&
					!matches.empty() &&
					SteamGridDB_GetIcons(g_Config.sSteamGridDBAPIKey, matches[0].id, &online, &cancel) == SteamGridDBResult::OK) {
					icons.insert(icons.end(), online.begin(), online.end());
				}
			})) {
			return false;
		}
	}
	if (icons.empty()) {
		return localFile();
	}
	const int selected = ArtworkPicker(icons, false, true, entry.title);
	if (selected == -2) {
		return localFile();
	}
	if (selected < 0) {
		return false;
	}
	*path = icons[selected].url;
	return true;
}

void Launcher::CreateShortcut(Entry &entry) {
	std::string name = entry.title, author = "naga", iconPath;
	appearance_->Get("ShortcutAuthor", &author);
	int selection = 0;
	const SDL_FRect iconRect{MARGIN + 20, TOP + 20, 260, 260};
	const SDL_FRect fields[] = {{392, TOP + 14, WIDTH - MARGIN - 406, 84}, {392, TOP + 106, WIDTH - MARGIN - 406, 84}, {378, TOP + 222, PillWidth("Create Shortcut"), 60}};
	stickNavigation_.Reset();
	repeatDirection_ = 0;
	const Restore backdrop(backdrop_, std::function<void()>([&] {
		Background(PAGE_DIM);
		PageHeader("Create HOME shortcut", entry.title);
		Panel(MARGIN, TOP, 300, 330, selection == 0);
		SDL_Texture *image = iconPath.empty() ? Artwork(entry) : RemoteImage(iconPath);
		if (image) {
			SDL_SetTextureAlphaMod(image, 255);
			Picture(image, iconRect, 14, true, true);
		} else {
			Line(iconRect, "PSP", 32, SOFT, 0);
		}
		Line({iconRect.x, iconRect.y + iconRect.h + 6, iconRect.w, 36}, "Icon", 19, selection == 0 ? INK : SOFT, 0);
		Panel(378, TOP, WIDTH - MARGIN - 378, 204);
		for (int i = 0; i < 2; ++i) {
			const auto &field = fields[i];
			const bool selected = i + 1 == selection;
			Round(field.x, field.y, field.w, field.h, 14, selected ? INK : SDL_Color{255, 255, 255, 12});
			Line({field.x + 18, field.y + 10, field.w - 36, 24}, i == 0 ? "Name" : "Author", 17, selected ? ON_INK : SOFT);
			Line({field.x + 18, field.y + 36, field.w - 36, 38}, i == 0 ? name : author, 23, selected ? ON_INK : INK, -1, selected);
		}
		Pill(fields[2], "I_QM_HOME", "Create Shortcut", INK, selection == 3);
	}));
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			if (Back(event)) {
				return;
			}
			const int direction = Navigate(event);
			if (direction == -1) {
				selection = 0;
			} else if (direction == 1 && selection == 0) {
				selection = 1;
			} else if (direction == -2) {
				selection = selection <= 1 ? 3 : selection - 1;
			} else if (direction == 2) {
				selection = selection == 0 || selection == 3 ? 1 : selection + 1;
			}
			bool activate = Confirm(event);
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const SDL_FPoint point{event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x,
									   event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y};
				if (point.y < TOP - 8 || point.y >= FOOTER_TOP) {
					return;
				}
				if (SDL_PointInRectFloat(&point, &iconRect)) {
					selection = 0;
					activate = true;
				}
				for (int i = 0; i < 3; ++i) {
					if (SDL_PointInRectFloat(&point, &fields[i])) {
						selection = i + 1;
						activate = true;
					}
				}
			}
			if (!activate) {
				continue;
			}
			if (selection == 0) {
				PickShortcutIcon(entry, &iconPath);
			} else if (selection < 3) {
				std::string next = selection == 1 ? name : author;
				if (Prompt(selection == 1 ? "HOME shortcut name" : "Author", &next) && !next.empty()) {
					(selection == 1 ? name : author) = std::move(next);
				}
			} else {
				std::vector<uint8_t> icon;
				std::string error;
				bool ok = false;
				auto info = InfoNow(entry.path, GameInfoFlags::ICON);
				Busy(
					"Installing HOME shortcut",
					[&](const auto &cancel) {
						const std::string source =
							iconPath.empty() ? std::string(ART_DIRECTORY) + "/" + entry.key + ".cover.png" : iconPath;
						if (startsWith(source, "https://") || startsWith(source, "http://")) {
							const auto status = SteamGridDB_DownloadImage(source, &icon, &cancel);
							if (status != SteamGridDBResult::OK) {
								error = Tr(SteamGridDB_ResultMessage(status));
								return;
							}
						} else {
							std::string data;
							if (File::GetFileSize(Path(source)) <= 24 * 1024 * 1024 && File::ReadBinaryFileToString(Path(source), &data)) {
								icon.assign(data.begin(), data.end());
							} else if (!iconPath.empty()) {
								error = Tr("The selected icon could not be read.");
								return;
							}
						}
						if (icon.empty()) {
							info->WaitUntilReady(GameInfoFlags::ICON);
							std::lock_guard<std::mutex> guard(info->lock);
							icon.assign(info->icon.data.begin(), info->icon.data.end());
						}
						ok = SwitchForwarder_Create(entry.path.ToString(), name, author, icon, &error);
					},
					false);
				Message(ok ? "HOME shortcut installed" : "Could not install shortcut", ok ? std::string_view(name) : Tr(error));
				if (ok) {
					appearance_->Set("ShortcutAuthor", author);
					return;
				}
			}
			stickNavigation_.Reset();
			repeatDirection_ = 0;
			break;
		}
		backdrop_();
		Footer(selection == 3 ? "A  Create Shortcut        B  Back" : "A  Edit        B  Back");
		Present();
	}
}

// Games don't fit in the memory of applet mode, so all there is to do is to install PPSSPP on the HOME Menu.
void Launcher::AppletInstaller() {
	enum class State { READY, INSTALLED, FAILED } state = State::READY;
	std::string error;
	std::vector<uint8_t> icon;
	size_t size = 0;
	if (const std::unique_ptr<uint8_t[]> file(g_VFS.ReadFile("launcher/icon.jpg", &size)); file) {
		icon.assign(file.get(), file.get() + size);
	}
	const SDL_FRect box{170, 140, WIDTH - 340, 400};
	const SDL_FRect picture{box.x + 40, box.y + 60, 280, 280};
	const float x = picture.x + picture.w + 44, width = box.x + box.w - 40 - x;
	SDL_FRect button{};
	while (Frame()) {
		SDL_Event event{};
		while (Poll(&event)) {
			bool activate = Confirm(event);
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const SDL_FPoint point{event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x,
									   event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y};
				activate = SDL_PointInRectFloat(&point, &button);
			}
			if (Back(event) || (activate && state == State::INSTALLED)) {
				return;
			}
			if (activate) {
				bool installed = false;
				Busy(
					"Installing HOME shortcut", [&](const auto &) { installed = SwitchForwarder_Create({}, "PPSSPP", {}, icon, &error); }, false);
				state = installed ? State::INSTALLED : State::FAILED;
				break;
			}
		}
		Background(PAGE_DIM);
		Round(box.x, box.y, box.w, box.h, 22, TILE);
		const auto image = atlasArt_.find("I_APP");
		if (image != atlasArt_.end()) {
			Picture(image->second, picture, 28, true, true);
		}
		Line({x, picture.y, width, 24}, "Applet mode", 17, SOFT);
		std::string_view title = Tr("Install PPSSPP on the HOME Menu");
		std::string_view text = Tr("PPSSPP is running in applet mode, which doesn't have enough memory to play games. "
								   "Install it on the HOME Menu, then start it from there.");
		const char *action = "Install";
		if (state == State::INSTALLED) {
			title = Tr("HOME shortcut installed");
			text = Tr("PPSSPP is on the HOME Menu now. Close this and start it from there.");
			action = "Quit";
		} else if (state == State::FAILED) {
			title = Tr("Could not install shortcut");
			text = Tr(error);
			action = "Retry";
		}
		float y = picture.y + 28;
		for (const std::string &line : Wrap(title, width, 28)) {
			Line({x, y, width, 38}, line, 28, INK, -1, false, true);
			y += 38;
		}
		Wrapped(x, y + 12, width, text, 19, 5, SOFT);
		button = Action(x, picture.y + picture.h - 25, "A", action, true, 1);
		Footer(state == State::INSTALLED ? "A  Quit" : state == State::FAILED ? "A  Retry        B  Quit" : "A  Install        B  Quit");
		Present();
	}
}
#endif

Result Launcher::Run() {
	File::CreateFullPath(Path(CONFIG_PATH).NavigateUp());
	if (!Init()) {
		const std::string error = StringFromFormat("SDL launcher startup failed: %s", SDL_GetError());
		ERROR_LOG(Log::System, "%s", error.c_str());
		ErrorApplicationConfig config{};
		errorApplicationCreate(&config, error.c_str(), nullptr);
		errorApplicationShow(&config);
		return {Action::Quit};
	}
#if !defined(__SWITCH2__)
	if (System_GetPropertyBool(SYSPROP_APPLET_MODE)) {
		AppletInstaller();
		return {Action::Quit};
	}
#endif
	backdrop_ = [this] { DrawLibrary(); };
	if (!startError_.empty()) {
		Message("Error loading file", Tr(startError_));
	}
	while (Frame()) {
		if (libraryGeneration_ != SwitchLibrary::Generation()) {
			LoadLibrary();
		}
		SDL_Event event{};
		while (Poll(&event, true)) {
			const bool store = view_ == VIEW_STORE;
			auto pageLibrary = [&](int direction) {
				if (store) {
					storeSelection_ = LibraryPage(storeSelection_, direction, STORE_COLUMNS, STORE_ROWS, (int)products_.size());
				} else {
					selection_ = view_ == VIEW_RECENT ? LibraryPage(selection_, direction, RECENT_PAGE, 1, (int)visible_.size())
													  : GridPage(selection_, direction);
				}
				settingsFocus_ = false;
			};
			auto openTab = [&](int tab) {
				view_ = TABS[(tab + TAB_COUNT) % TAB_COUNT];
				settingsFocus_ = false;
				if (view_ == VIEW_STORE) {
					RefreshProducts();
					RetryArtwork();
				}
				FilterLibrary();
			};
			if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
				(event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || event.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) {
				if (pageDirection_) {
					pageLibrary(pageDirection_);
				}
				continue;
			}
			if (event.type == SDL_EVENT_KEY_DOWN && (event.key.key == SDLK_PAGEUP || event.key.key == SDLK_PAGEDOWN)) {
				pageLibrary(event.key.key == SDLK_PAGEUP ? -1 : 1);
				continue;
			}
			const int direction = Navigate(event);
			bool activate = Confirm(event);
			bool menu = Menu(event);
			bool tappedButton = false;
			if (Button(event, SDL_GAMEPAD_BUTTON_START, SDLK_S)) {
				Settings();
			}
#if defined(__SWITCH2__)
			// Minus starts the highlighted game with GameShare; X searches
			if (Button(event, SDL_GAMEPAD_BUTTON_NORTH, SDLK_F) && !store) {
				Prompt("Search library", &search_);
				FilterLibrary();
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_BACK, SDLK_G) && !store && !settingsFocus_ && !visible_.empty()) {
				if (Ask("GameShare", "Play this game with another Nintendo Switch or Nintendo Switch 2 console? kaiHEN must be running in a game that supports GameShare.")) {
					gameShare_ = true;
					LaunchFile(games_[visible_[selection_]].path);
					if (result_.action != Action::Launch) {
						gameShare_ = false;
					}
				}
			}
#else
			if (Button(event, SDL_GAMEPAD_BUTTON_BACK, SDLK_F) && !store) {
				Prompt("Search library", &search_);
				FilterLibrary();
			}
#endif
			if (Button(event, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDLK_Q)) {
				openTab(TabOf(view_) - 1);
			}
			if (Button(event, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDLK_E)) {
				openTab(TabOf(view_) + 1);
			}
			if (Back(event)) {
				if (settingsFocus_) {
					settingsFocus_ = false;
				} else if (Ask("Quit PPSSPP?", "Exit to the HOME Menu")) {
					running_ = false;
				}
			}
			if (settingsFocus_) {
				settingsFocus_ = direction != 2;
			} else if (direction == -2 && (store ? storeState_ != StoreState::READY || storeSelection_ < STORE_COLUMNS
												 : visible_.empty() || (view_ == VIEW_RECENT ? RecentMove(selection_, -2) == selection_ : GridTopRow(selection_)))) {
				settingsFocus_ = true;
			} else if (direction && store && storeState_ == StoreState::READY) {
				const int last = (int)products_.size() - 1;
				const int next = storeSelection_ + (direction == 2 ? STORE_COLUMNS : direction == -2 ? -STORE_COLUMNS : direction);
				if (next <= last || storeSelection_ / STORE_COLUMNS < last / STORE_COLUMNS) {
					storeSelection_ = std::clamp(next, 0, last);
				}
				Sound(0);
			} else if (direction && !store && !visible_.empty()) {
				selection_ = view_ == VIEW_RECENT ? RecentMove(selection_, direction)
												  : GridMove(selection_, direction);
				Sound(0);
			}
			if (event.type == SDL_EVENT_FINGER_DOWN) {
				touchX_ = event.tfinger.x;
				touchAt_ = SDL_GetTicks();
				touchDelta_ = 0;
			}
			if (event.type == SDL_EVENT_FINGER_MOTION) {
				touchDelta_ = event.tfinger.x - touchX_;
			}
			if (event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				const float x = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.x : event.button.x;
				const float y = event.type == SDL_EVENT_FINGER_UP ? event.tfinger.y : event.button.y;
				const int count = store ? (int)products_.size() : (int)visible_.size();
				if (std::abs(touchDelta_) > 80 && event.type == SDL_EVENT_FINGER_UP && count) {
					pageLibrary(touchDelta_ > 0 ? -1 : 1);
				} else if (y < TOP) {
					SDL_FPoint point{x, y};
					if (SDL_PointInRectFloat(&point, &SETTINGS_BUTTON)) {
						Settings();
					} else {
						for (int tab = 0; tab < TAB_COUNT; ++tab) {
							if (SDL_PointInRectFloat(&point, &tabRects_[tab])) {
								openTab(tab);
								break;
							}
						}
					}
				} else if (store ? storeState_ == StoreState::FAILED : visible_.empty()) {
					const SDL_FPoint point{x, y};
					settingsFocus_ = false;
					activate = SDL_PointInRectFloat(&point, &EMPTY_BUTTON);
				} else if (store) {
					const SDL_FPoint point{x, y};
					const bool launch = SDL_PointInRectFloat(&point, &launchRect_), details = SDL_PointInRectFloat(&point, &menuRect_);
					if (launch || details) {
						activate = launch;
						menu = details;
						settingsFocus_ = false;
						tappedButton = true;
					}
				}
				if (!tappedButton && y >= TOP && !(std::abs(touchDelta_) > 80 && event.type == SDL_EVENT_FINGER_UP)) {
					for (int i = 0; i < count; ++i) {
						constexpr int perPage = STORE_COLUMNS * STORE_ROWS;
						if (store ? i / perPage != storeSelection_ / perPage
								  : view_ == VIEW_RECENT ? i / RECENT_PAGE != selection_ / RECENT_PAGE : GridPageOf(i) != GridPageOf(selection_)) {
							continue;
						}
						SDL_FPoint point{x, y};
						SDL_FRect rect = store ? ProductRect(i) : CoverRect(i);
						if (!SDL_PointInRectFloat(&point, &rect)) {
							continue;
						}
						(store ? storeSelection_ : selection_) = i;
						settingsFocus_ = false;
						menu = event.type == SDL_EVENT_FINGER_UP && SDL_GetTicks() - touchAt_ > 650;
						activate = tapSelection_ == i && SDL_GetTicks() - tapAt_ < 400;
						tapSelection_ = i;
						tapAt_ = SDL_GetTicks();
						break;
					}
				}
			}
			if (activate && settingsFocus_) {
				Settings();
			} else if (view_ == VIEW_STORE) {
				// A tap that just opened this tab isn't for what is under it.
				if (!store || !(activate || menu) || settingsFocus_) {
					continue;
				}
				if (storeState_ == StoreState::FAILED) {
					storeState_ = StoreState::CLOSED;
				} else if (storeState_ != StoreState::READY) {
					continue;
				} else if (menu) {
					ProductPage(storeSelection_);
				} else if (!products_[storeSelection_].installed) {
					InstallProduct(storeSelection_);
				} else {
					LaunchFile(GetSysDirectory(DIRECTORY_GAME) / products_[storeSelection_].file);
				}
			} else if (activate && visible_.empty()) {
				if (view_ == VIEW_ALL) {
					Settings();
				} else {
					openTab(TabOf(VIEW_ALL));
				}
			} else if (!visible_.empty()) {
				Entry &entry = games_[visible_[selection_]];
				if (menu) {
					GameMenu(entry);
					FilterLibrary();
				} else if (activate) {
					LaunchFile(entry.path);
				}
			}
		}
		RenderLibrary();
	}
	if (result_.action == Action::Launch) {
#if defined(__SWITCH2__)
		result_.gameshare = gameShare_;
#endif
		const std::string key = ArtKey(Path(result_.path));
		recentKeys_.erase(std::remove(recentKeys_.begin(), recentKeys_.end(), key), recentKeys_.end());
		recentKeys_.insert(recentKeys_.begin(), key);
		if (recentKeys_.size() > 30) {
			recentKeys_.resize(30);
		}
	}
	Save();
	if (result_.action == Action::Unavailable) {
		result_.action = Action::Quit;
	}
	return result_;
}

} // namespace

Result Run(const std::string &startError) {
	// Closed from the HOME Menu, a program ends where it is. With the lock, appletMainLoop() says so and the settings are saved first.
	appletLockExit();
	const Result result = Launcher(startError).Run();
	appletUnlockExit();
	return result;
}

void RecordLaunch(const Path &path) {
	IniFile config;
	LoadLauncherConfig(config);
	Section *section = config.GetOrCreateSection("Recent");
	const std::string key = ArtKey(path);
	std::vector<std::string> recent{key};
	for (int i = 0; i < 30; ++i) {
		std::string previous;
		section->Get(StringFromInt(i), &previous);
		if (!previous.empty() && previous != key) {
			recent.push_back(std::move(previous));
		}
	}
	section->Clear();
	for (size_t i = 0; i < std::min(recent.size(), (size_t)30); ++i) {
		section->Set(StringFromInt((int)i), recent[i]);
	}
	if (!WriteLauncherConfig(config)) {
		ERROR_LOG(Log::System, "Could not save launch history");
	}
}

} // namespace SwitchLauncher
