// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// The in-game menu's pages on the Switch. The rest of GamePauseScreen is in PauseScreen.cpp.

#include <algorithm>
#include <set>

#include "Common/Data/Text/I18n.h"
#include "Common/GPU/Vulkan/SwitchLSFG.h"
#include "Common/Input/InputState.h"
#include "Common/Input/KeyCodes.h"
#include "Common/StringUtils.h"
#include "Common/TimeUtil.h"
#include "Common/UI/Context.h"
#include "Common/UI/Notice.h"
#include "Common/UI/PopupScreens.h"
#include "Common/UI/Root.h"
#include "Common/UI/ScreenManager.h"
#include "Common/UI/ScrollView.h"
#include "Core/Config.h"
#include "Core/CwCheat.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/HLE/NetAdhocCommon.h"
#include "Core/HLE/sceKernelModule.h"
#include "Core/HLE/sceNet.h"
#include "Core/HLE/sceNetAdhoc.h"
#include "Core/HLE/sceNetInet.h"
#include "Core/HLE/sceUmd.h"
#include "Core/RetroAchievements.h"
#include "Core/SaveState.h"
#include "Core/System.h"
#include "Core/Util/GameDB.h"
#include "SDL/SwitchGameShare.h"
#include "UI/AdhocServerScreen.h"
#include "UI/CwCheatScreen.h"
#include "UI/DisplayLayoutScreen.h"
#include "UI/EmuScreen.h"
#include "UI/GameInfoCache.h"
#include "UI/GameSettingsScreen.h"
#include "UI/LoadStateConfirmScreen.h"
#include "UI/MainScreen.h"
#include "UI/PauseScreen.h"
#include "UI/RetroAchievementScreens.h"
#include "UI/SettingsPage.h"
#include "UI/Settings/MainSettingsPages.h"
#include "UI/SwitchGameInfoScreen.h"
#include "UI/SwitchQuickMenu.h"
#include "UI/TouchControlLayoutScreen.h"

using namespace UI;
using SwitchUI::MenuItem;
using SwitchUI::MenuPill;
using SwitchUI::MenuTile;
using SwitchUI::PAGE_MARGIN;
using SwitchUI::PageRow;
using SwitchUI::Text;

static bool IsFrameDump() {
	return PSP_CoreParameter().fileType == IdentifiedFileType::PPSSPP_GE_DUMP;
}

class SwitchFrameGenOverlayScreen : public UIBaseDialogScreen, public SettingsPageHost {
public:
	explicit SwitchFrameGenOverlayScreen(const Path &gamePath) : UIBaseDialogScreen(gamePath) {}
	~SwitchFrameGenOverlayScreen() override {
		g_Config.Save("SwitchFrameGenOverlayScreen");
	}
	const char *tag() const override { return "SwitchFrameGen"; }
	bool isTransparent() const override { return true; }
	Margins RootMargins() const override { return Margins(0); }
	ViewLayoutMode LayoutMode() const override { return ViewLayoutMode::ApplyInsets; }
	bool ReserveHiddenNavBar() const override { return true; }
	bool LimitContentArea() const override { return false; }

	ScreenManager *PageScreenManager() override { return screenManager(); }
	int PageRequesterToken() override { return GetRequesterToken(); }
	void RecreatePageViews() override { RecreateViews(); }
	const Path &PageGamePath() const override { return gamePath_; }
	void RestartOrDo(std::function<void()> otherwise) override {
		if (otherwise)
			otherwise();
	}

protected:
	void CreateViews() override {
		EnableFocusMovement(true);
		AnchorLayout *root = new AnchorLayout(new LayoutParams(FILL_PARENT, FILL_PARENT));
		root_ = root;
		const SwitchUI::OverlayPage overlay = SwitchUI::CreateOverlayPage(this, root, Text("Frame Generation", I18NCat::GRAPHICS));
		SettingsPage page(I18NCat::GRAPHICS, this);
		BuildSwitchFrameGenPage(&page);
		CreateSettingViews(page, overlay.list, screenManager());
	}
};

static bool SaveStatesAllowed() {
	if (Achievements::HardcoreModeActive() && !g_Config.bAchievementsSaveStateInHardcoreMode) {
		return false;
	}
	if (IsNetworkConnected() && !g_Config.bAllowSavestateWhileConnected) {
		return false;
	}
	return !IsFrameDump() && PSP_CoreParameter().fileToStart.GetFilename() != "vshmain.prx";
}

static std::string CheatCount() {
	int total = 0, enabled = 0;
	for (const CheatFileInfo &cheat : CWCheatEngine(g_paramSFO.GetDiscID()).FileInfo()) {
		if (cheat.hasCode) {
			total++;
			enabled += cheat.enabled;
		}
	}
	return total > 0 ? StringFromFormat("%d / %d", enabled, total) : std::string();
}

static void AddNetworkNotices(ScreenManager *screenManager, LinearLayout *parent) {
	auto nw = GetI18NCategory(I18NCat::NETWORKING);
	const InfraDNSConfig &dnsConfig = GetInfraDNSConfig();
	if (dnsConfig.loaded && __NetApctlConnected()) {
		parent->Add(new NoticeView(NoticeLevel::SUCCESS, ApplySafeSubstitutions("%1: %2", nw->T("Network connected"), nw->T("Infrastructure")), ""))->SetRoundCorners();
		if (dnsConfig.state == InfraGameState::NotWorking) {
			parent->Add(new NoticeView(NoticeLevel::WARN, nw->T("Some network functionality in this game is not working"), ""))->SetRoundCorners();
			if (!dnsConfig.workingIDs.empty()) {
				std::string text(nw->T("Other versions of this game that should work:"));
				for (const std::string &id : dnsConfig.workingIDs) {
					text += "\n - " + id;
				}
				parent->Add(new TextView(text));
			}
		} else if (dnsConfig.state == InfraGameState::Unknown) {
			parent->Add(new NoticeView(NoticeLevel::WARN, nw->T("Network functionality in this game is not guaranteed"), ""))->SetRoundCorners();
		}
		if (!dnsConfig.revivalTeam.empty()) {
			parent->Add(new TextView(nw->T("Infrastructure server provided by:")));
			parent->Add(new TextView(dnsConfig.revivalTeam));
			if (!dnsConfig.revivalTeamURL.empty()) {
				parent->Add(new TextView(dnsConfig.revivalTeamURL));
			}
		}
	} else if (NetAdhocctl_GetState() >= ADHOCCTL_STATE_CONNECTED) {
		AdhocServerListEntry entry{};
		if (AdhocGetServerByHost(g_Config.sProAdhocServer, &entry)) {
			parent->Add(new NoticeView(NoticeLevel::SUCCESS, ApplySafeSubstitutions("%1: %2", nw->T("AdHoc server"), nw->T("Connected")), ""))->SetRoundCorners();
			Choice *status = parent->Add(new Choice(ApplySafeSubstitutions(nw->T("Server status: %1"), entry.name), ImageID("I_INFO")));
			status->SetRoundCorners();
			status->OnClick.Add([screenManager, entry](EventParams &) {
				screenManager->push(new AdhocServerInfoScreen(entry));
			});
		} else {
			parent->Add(new NoticeView(NoticeLevel::SUCCESS, ApplySafeSubstitutions("%1: %2 (%3)", nw->T("AdHoc server"), nw->T("Connected"), g_Config.sProAdhocServer), ""))->SetRoundCorners();
		}
	} else {
		parent->Add(new NoticeView(NoticeLevel::SUCCESS, nw->T("Network connected"), ""))->SetRoundCorners();
	}
}

// Takes the place of the save states when they can't be used: says why, and shows what else there is to know.
static View *CreateStatusCard(ScreenManager *screenManager) {
	auto ac = GetI18NCategory(I18NCat::ACHIEVEMENTS);
	LinearLayout *card = new LinearLayout(ORIENT_VERTICAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f));
	card->SetPadding(Margins(16));
	card->SetBG(Drawable(SwitchUI::TILE));
	card->View::SetRoundCorners(RoundCorners::All);
	card->SetRadiusFactor(SwitchUI::TILE_RADIUS / screenManager->getUIContext()->GetTheme().choiceRoundRadius);
	ScrollView *scroll = card->Add(new ScrollView(ORIENT_VERTICAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
	LinearLayout *list = scroll->Add(new LinearLayoutList(ORIENT_VERTICAL, new LayoutParams(FILL_PARENT, WRAP_CONTENT)));
	list->SetSpacing(8.0f);

	if (IsNetworkConnected()) {
		AddNetworkNotices(screenManager, list);
	}
	if (Achievements::HardcoreModeActive() && !g_Config.bAchievementsSaveStateInHardcoreMode) {
		list->Add(new NoticeView(NoticeLevel::INFO, ac->T("Save states not available in Hardcore Mode"), ""))->SetRoundCorners();
	}
	if (Achievements::IsActive()) {
		list->Add(new GameAchievementSummaryView(0));
	}
	const std::set<uint32_t> challenges = Achievements::GetActiveChallengeIDs();
	if (!challenges.empty()) {
		list->Add(new ItemHeader(ac->T("Active Challenges")));
		for (uint32_t id : challenges) {
			const rc_client_achievement_t *achievement = rc_client_get_achievement_info(Achievements::GetClient(), id);
			if (achievement) {
				list->Add(new AchievementView(achievement));
			}
		}
	}
	if (IsFrameDump()) {
		const std::string id = g_paramSFO.GetDiscID();
		list->Add(new TextView(id));
		std::vector<GameDBInfo> infos;
		if (g_gameDB.GetGameInfos(id, &infos)) {
			for (const GameDBInfo &info : infos) {
				list->Add(new TextView(info.title));
			}
		}
	}
	return card;
}

Margins GamePauseScreen::RootMargins() const {
	return Margins(0);
}

void GamePauseScreen::CreateViews() {
	if (!opened_) {
		opened_ = true;
		EnableFocusMovement(true);
	}
	stateCard_ = nullptr;
	if (showStates_ && SaveStatesAllowed()) {
		CreateStatesPage();
	} else {
		showStates_ = false;
		CreateMainPage();
	}
}

std::vector<MenuItem> GamePauseScreen::CreateMenuItems() {
	auto gr = GetI18NCategory(I18NCat::GRAPHICS);
	auto pa = GetI18NCategory(I18NCat::PAUSE);
	auto ac = GetI18NCategory(I18NCat::ACHIEVEMENTS);
	auto ms = GetI18NCategory(I18NCat::MAINSETTINGS);
	const auto onOff = [](bool on) { return std::string(Text(on ? "On" : "Off")); };

	std::vector<MenuItem> items;
	const auto add = [&items](const char *icon, uint32_t color, std::string_view title, std::function<void()> action) -> MenuItem & {
		MenuItem &item = items.emplace_back();
		item.icon = ImageID(icon);
		item.color = color;
		item.title = title;
		item.action = std::move(action);
		return item;
	};

	if (!IsFrameDump()) {
		const std::string pages = std::string(ms->T("Graphics")) + ", " + std::string(ms->T("Audio")) + ", " + std::string(ms->T("Controls"));
		add("I_QM_SETTINGS", SwitchUI::BLUE, pa->T("Settings"), [this] {
			screenManager()->push(new GameSettingsScreen(gamePath_));
		}).detail = [pages] { return pages; };
	}

	if (__KernelIsRunningVSH() && __UmdIsInserted()) {
		add("I_QM_DISC", SwitchUI::RED, pa->T("Eject UMD"), [this] {
			__UmdEject();
			RecreateViews();
		});
	} else if (__KernelIsRunningVSH() || getUMDReplacePermit()) {
		const bool insert = __KernelIsRunningVSH();
		add("I_QM_DISC", SwitchUI::RED, pa->T(insert ? "Insert UMD" : "Switch UMD"), [this, insert] {
			screenManager()->push(new UmdReplaceScreen(insert));
		});
	}

	if (g_Config.iGPUBackend == (int)GPUBackend::VULKAN || g_Config.iGPUBackend == (int)GPUBackend::DEKO3D) {
		MenuItem &item = add("I_QM_FRAMES", SwitchUI::GREEN, Text("Frame Generation", I18NCat::GRAPHICS), [this] {
			screenManager()->push(new SwitchFrameGenOverlayScreen(gamePath_));
		});
		item.toggled = [] { return SwitchLSFG_IsEnabled(); };
		item.detail = []() -> std::string {
			if (SwitchLSFG_IsEnabled()) {
				if (SwitchLSFG_IsPreparing())
					return std::string(Text("Preparing"));
				if (SwitchLSFG_IsHighRatePassthrough())
					return std::string(Text("Native"));
				if (SwitchLSFG_GetMode() == SwitchLSFGMode::Fixed)
					return StringFromFormat("Fixed %ux", SwitchLSFG_GetMultiplier());
				const uint32_t target = SwitchLSFG_GetTargetFps();
				return target > 0u ? StringFromFormat("Adaptive %u", target) : std::string(Text("Adaptive"));
			}
			const SwitchMakoPostConfig mako = SwitchLSFG_GetMakoPostConfig();
			if (mako.scalerEnabled && mako.smaaEnabled)
				return "Scaler + SMAA";
			if (mako.scalerEnabled)
				return "MAKO Scaler";
			if (mako.smaaEnabled)
				return "MAKO SMAA";
			return std::string(Text("Off"));
		};
		item.enabled = [this] { return !bootPending_; };
	}

	if (SwitchGameShare::Active()) {
		// The other console plays alone, or with this console.
		MenuItem &item = add("I_QM_PLAYERS", SwitchUI::ORANGE, "GameShare", [] {
			SwitchGameShare::SetGuestOnly(!SwitchGameShare::GuestOnly());
		});
		item.toggled = [] { return SwitchGameShare::GuestOnly(); };
		item.detail = [] { return std::string(Text("Other console plays alone")); };
	}

	if (g_Config.bEnableCheats && !IsFrameDump()) {
		add("I_QM_CHEATS", SwitchUI::ORANGE, pa->T("Cheats"), [this] {
			screenManager()->push(new CwCheatScreen(gamePath_));
		}).detail = [count = CheatCount()] { return count; };
	}

	if (g_Config.bAchievementsEnable && Achievements::HasAchievementsOrLeaderboards()) {
		MenuItem &item = add("I_QM_CUP", SwitchUI::VIOLET, ac->T("Achievements"), [this] {
			screenManager()->push(new RetroAchievementsListScreen(gamePath_));
		});
		rc_client_user_game_summary_t summary{};
		rc_client_get_user_game_summary(Achievements::GetClient(), &summary);
		const int total = (int)summary.num_promoted_achievements, unlocked = (int)summary.num_unlocked_achievements;
		if (total > 0) {
			item.detail = [unlocked, total] { return StringFromFormat("%d / %d", unlocked, total); };
			item.progress = [unlocked, total] { return (float)unlocked / (float)total; };
		}
	}

	add("I_QM_LAYOUT", SwitchUI::VIOLET, gr->T("Display layout & effects"), [this] {
		screenManager()->push(new DisplayLayoutScreen(gamePath_));
	});

	if (g_Config.bShowTouchControls) {
		add("I_QM_PAD", SwitchUI::BLUE, GetI18NCategory(I18NCat::CONTROLS)->T("Edit touch control layout"), [this] {
			screenManager()->push(new TouchControlLayoutScreen(gamePath_));
		});
	}

	MenuItem &behind = add("I_QM_BEHIND", SwitchUI::GREEN, Text("Run game behind menu"), [] {
		g_Config.bRunBehindPauseMenu = !g_Config.bRunBehindPauseMenu;
	});
	behind.toggled = [] { return g_Config.bRunBehindPauseMenu || MustRunBehind(); };
	behind.detail = [onOff, toggled = behind.toggled] { return onOff(toggled()); };
	behind.enabled = [] { return !MustRunBehind(); };

	add("I_QM_INFO", SwitchUI::ORANGE, Text("Game information"), [this] {
		screenManager()->push(new SwitchGameInfoScreen(gamePath_));
	});
	return items;
}

void GamePauseScreen::CreateMainPage() {
	auto di = GetI18NCategory(I18NCat::DIALOG);
	const bool states = SaveStatesAllowed();

	LinearLayout *page = new LinearLayout(ORIENT_VERTICAL);
	page->SetTag("Main");
	page->SetSpacing(0.0f);
	root_ = page;

	const std::string title = g_gameInfoCache->GetInfo(nullptr, gamePath_, GameInfoFlags::PARAM_SFO)->GetTitle();
	std::string status(Text("Paused"));
	char presence[256];
	const size_t length = Achievements::IsActive() ? Achievements::GetRichPresenceMessage(presence, sizeof(presence)) : 0;
	if (length > 0 && length != (size_t)-1) {
		status = std::string(presence, length);
	} else if (states && IsNetworkConnected()) {
		status = GetI18NCategory(I18NCat::NETWORKING)->T("Network connected");
	}
	page->Add(SwitchUI::MenuTitle(title, status, PageRow(52.0f, 34.0f)));

	LinearLayout *body = page->Add(new LinearLayout(ORIENT_HORIZONTAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f, Margins(PAGE_MARGIN, 14, PAGE_MARGIN, 0))));
	body->SetSpacing(18.0f);
	if (states) {
		stateCard_ = body->Add(new SwitchUI::StateCard(saveStatePrefix_, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
		stateCard_->onLoad = [this] { LoadSlot(g_Config.iCurrentStateSlot); };
		stateCard_->onSave = [this] { SaveSlot(g_Config.iCurrentStateSlot); };
		stateCard_->onOpen = [this] { ShowStatesPage(true); };
	} else {
		body->Add(CreateStatusCard(screenManager()));
	}

	std::vector<MenuItem> items = CreateMenuItems();
	const size_t tileCount = std::min(items.size(), (size_t)4);
	LinearLayout *tiles = body->Add(new LinearLayout(ORIENT_VERTICAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
	tiles->SetSpacing(18.0f);
	for (size_t i = 0; i < tileCount; i += 2) {
		LinearLayout *row = tiles->Add(new LinearLayout(ORIENT_HORIZONTAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
		row->SetSpacing(18.0f);
		for (size_t j = i; j < std::min(i + 2, tileCount); j++) {
			row->Add(new MenuTile(items[j], new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
		}
	}

	MenuItem resume;
	resume.icon = ImageID("I_QM_PLAY");
	resume.title = Text("Resume", I18NCat::DEVELOPER);
	resume.action = [this] { TriggerFinish(DR_BACK); };
	MenuPill *resumePill = new MenuPill(resume, true);

	std::vector<MenuPill *> pills{resumePill};
	for (size_t i = tileCount; i < items.size(); i++) {
		pills.push_back(new MenuPill(items[i]));
	}
	if (states && g_Config.iRewindSnapshotInterval > 0 && !Achievements::HardcoreModeActive()) {
		MenuItem rewind;
		rewind.icon = ImageID("I_QM_REWIND");
		rewind.title = GetI18NCategory(I18NCat::PAUSE)->T("Rewind");
		rewind.enabled = [] { return SaveState::CanRewind(); };
		rewind.action = [this] {
			CloseAfterStateLoad([](SaveState::Callback callback) {
				SaveState::Rewind(callback);
			});
		};
		pills.push_back(new MenuPill(rewind));
	}

	MenuItem exit;
	exit.icon = ImageID("I_QM_EXIT");
	exit.title = g_Config.bPauseMenuExitsEmulator ? di->T("Exit") : Text("Exit to launcher");
	exit.enabled = [this] { return !bootPending_; };
	exit.action = [this] {
		EventParams e{};
		OnExit(e);
	};
	page->Add(new SwitchUI::PillRow(pills, new MenuPill(exit), PageRow(SwitchUI::PILL_HEIGHT, 20.0f)));

	std::vector<SwitchUI::ButtonHint> hints{{"A", "", [this] {
		return std::string(stateCard_ && stateCard_->HasFocus() ? Text("Save states", I18NCat::SAVEDATA) : GetI18NCategory(I18NCat::DIALOG)->T("Select"));
	}}};
	if (states && g_Config.iSaveStateSlotCount > 1) {
		hints.push_back({"L R", std::string(Text("Slot"))});
	}
	hints.push_back({"B", resume.title});
	page->Add(SwitchUI::ButtonHints(hints))->ReplaceLayoutParams(PageRow(30.0f, 28.0f, 30.0f));

	root_->SetDefaultFocusView(stateCard_ ? (View *)stateCard_ : resumePill);
}

void GamePauseScreen::CreateStatesPage() {
	auto di = GetI18NCategory(I18NCat::DIALOG);
	auto pa = GetI18NCategory(I18NCat::PAUSE);
	const bool canLoad = !Achievements::HardcoreModeActive();
	const int count = g_Config.iSaveStateSlotCount;
	g_Config.iCurrentStateSlot = std::clamp(g_Config.iCurrentStateSlot, 0, count - 1);

	LinearLayout *page = new LinearLayout(ORIENT_VERTICAL);
	page->SetTag("States");
	page->SetSpacing(0.0f);
	root_ = page;

	LinearLayout *header = page->Add(new LinearLayout(ORIENT_HORIZONTAL, PageRow(52.0f, 34.0f)));
	header->SetSpacing(18.0f);
	header->Add(SwitchUI::MenuBackButton([this] { ShowStatesPage(false); }));
	std::string warning;
	if (PSP_CoreParameter().compat.flags().SaveStatesNotRecommended) {
		warning = pa->T("Using save states is not recommended in this game");
	}
	header->Add(SwitchUI::MenuTitle(Text("Save states", I18NCat::SAVEDATA), warning, new LinearLayoutParams(FILL_PARENT, 52.0f, 1.0f)));

	// The slots have room around them for the ring that shows which one is selected.
	constexpr float ROOM = 6.0f;
	ScrollView *scroll = page->Add(new ScrollView(ORIENT_VERTICAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f, Margins(PAGE_MARGIN - ROOM, 8, PAGE_MARGIN - ROOM, 0))));
	LinearLayout *rows = scroll->Add(new LinearLayout(ORIENT_VERTICAL, new LayoutParams(FILL_PARENT, WRAP_CONTENT)));
	rows->SetSpacing(6.0f);
	constexpr int COLUMNS = 3;
	for (int i = 0; i < count; i += COLUMNS) {
		LinearLayout *row = rows->Add(new LinearLayout(ORIENT_HORIZONTAL, new LinearLayoutParams(FILL_PARENT, 224.0f)));
		row->SetSpacing(6.0f);
		for (int slot = i; slot < i + COLUMNS; slot++) {
			if (slot >= count) {
				row->Add(new Spacer(new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
				continue;
			}
			SwitchUI::StateTile *tile = row->Add(new SwitchUI::StateTile(saveStatePrefix_, slot, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
			if (slot == g_Config.iCurrentStateSlot) {
				root_->SetDefaultFocusView(tile);
			}
		}
	}

	const auto pending = [this] {
		return SaveState::IsSlotSavePending(saveStatePrefix_, g_Config.iCurrentStateSlot);
	};
	const auto used = [this, pending] {
		return SaveState::HasSaveInSlot(saveStatePrefix_, g_Config.iCurrentStateSlot) && !pending();
	};
	std::vector<MenuPill *> pills;
	const auto add = [&pills](const char *icon, std::string_view title, std::function<bool()> enabled, std::function<void()> action, bool primary = false) {
		MenuItem item;
		item.icon = ImageID(icon);
		item.title = title;
		item.enabled = std::move(enabled);
		item.action = std::move(action);
		pills.push_back(new MenuPill(item, primary));
	};
	if (canLoad) {
		add("I_QM_PLAY", di->T("Load"), used, [this] { LoadSlot(g_Config.iCurrentStateSlot); }, true);
	}
	add("I_QM_SAVE", di->T("Save"), [pending] { return !pending(); }, [this] { SaveSlot(g_Config.iCurrentStateSlot); }, !canLoad);
	add("I_QM_DELETE", di->T("Delete"), used, [this] { DeleteSlot(g_Config.iCurrentStateSlot); });
	MenuPill *undoLoad = nullptr;
	if (g_Config.bEnableStateUndo && canLoad) {
		add("I_QM_UNDO", pa->T("Undo last save"), [this] { return SaveState::HasUndoLastSave(saveStatePrefix_); }, [this] {
			SaveState::UndoLastSave(saveStatePrefix_);
			RecreateViews();
		});
		add("I_QM_UNDO", pa->T("Undo last load"), [canUndo = SaveState::HasUndoLoad(saveStatePrefix_)] { return canUndo; }, [this] {
			CloseAfterStateLoad([this](SaveState::Callback callback) {
				SaveState::UndoLoad(saveStatePrefix_, callback);
			});
		});
		undoLoad = pills.back();
		pills.pop_back();
	}
	page->Add(new SwitchUI::PillRow(pills, undoLoad, PageRow(SwitchUI::PILL_HEIGHT, 14.0f)));

	std::vector<SwitchUI::ButtonHint> hints{{"X", std::string(di->T("Save"))}};
	if (canLoad) {
		hints.push_back({"Y", std::string(di->T("Load"))});
	}
	hints.push_back({"B", std::string(di->T("Back"))});
	page->Add(SwitchUI::ButtonHints(hints))->ReplaceLayoutParams(PageRow(30.0f, 28.0f, 30.0f));
}

void GamePauseScreen::ShowStatesPage(bool show) {
	PlayUISound(show ? UISound::CONFIRM : UISound::BACK);
	showStates_ = show;
	RecreateViews();
}

bool GamePauseScreen::key(const KeyInput &key) {
	const bool pressed = (key.flags & KeyInputFlags::DOWN) && !(key.flags & KeyInputFlags::IS_REPEAT);
	if (pressed && (IsAcceptKey(key) || key.keyCode == NKCODE_BUTTON_1 || key.keyCode == NKCODE_BUTTON_4) && time_now_d() < createdTime_ + 0.4) {
		// Still meant for the game, and it would load or save a state here.
		return true;
	}
	if (pressed && !ignoreInput_ && (stateCard_ || showStates_)) {
		if (stateCard_ && (IsTabLeftKey(key) || IsTabRightKey(key))) {
			stateCard_->Step(IsTabLeftKey(key) ? -1 : 1);
			return true;
		}
		if (key.keyCode == NKCODE_BUTTON_1) {  // X
			SaveSlot(g_Config.iCurrentStateSlot);
			return true;
		}
		if (key.keyCode == NKCODE_BUTTON_4) {  // Y
			LoadSlot(g_Config.iCurrentStateSlot);
			return true;
		}
		if (showStates_ && IsEscapeKey(key)) {
			ShowStatesPage(false);
			return true;
		}
	}
	return UIBaseDialogScreen::key(key);
}

void GamePauseScreen::LoadSlot(int slot) {
	if (stateLoadDone_ || Achievements::HardcoreModeActive() || !SaveState::HasSaveInSlot(saveStatePrefix_, slot) || SaveState::IsSlotSavePending(saveStatePrefix_, slot) || NetworkWarnUserIfOnlineAndCantSavestate()) {
		return;
	}
	g_Config.iCurrentStateSlot = slot;
	const auto load = [this, slot] {
		CloseAfterStateLoad([this, slot](SaveState::Callback callback) {
			SaveState::LoadSlot(saveStatePrefix_, slot, callback);
		});
	};
	if (!g_Config.bConfirmLoadState) {
		load();
		return;
	}
	screenManager()->push(new LoadStateConfirmScreen(saveStatePrefix_, slot, [load](bool result) {
		if (result) {
			load();
		}
	}));
}

void GamePauseScreen::SaveSlot(int slot) {
	if (stateLoadDone_ || SaveState::IsSlotSavePending(saveStatePrefix_, slot) || NetworkWarnUserIfOnlineAndCantSavestate()) {
		return;
	}
	g_Config.iCurrentStateSlot = slot;
	SaveState::SaveSlot(saveStatePrefix_, slot, &ShowMessageAfterSaveStateAction);
	TriggerFinish(DR_CANCEL);
}

void GamePauseScreen::DeleteSlot(int slot) {
	if (!SaveState::HasSaveInSlot(saveStatePrefix_, slot) || SaveState::IsSlotSavePending(saveStatePrefix_, slot)) {
		return;
	}
	auto di = GetI18NCategory(I18NCat::DIALOG);
	const std::string message = std::string(di->T("DeleteConfirmSaveState")) + "\n\n" + SwitchUI::SlotName(slot) + "\n" + SaveState::GetSlotDateAsString(saveStatePrefix_, slot);
	screenManager()->push(new MessagePopupScreen(di->T("Delete"), message, di->T("Delete"), di->T("Cancel"), [this, slot](bool yes) {
		if (yes) {
			SaveState::DeleteSlot(saveStatePrefix_, slot);
			RecreateViews();
		}
	}));
}
