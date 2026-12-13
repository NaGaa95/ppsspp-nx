// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "Common/Data/Text/I18n.h"
#include "Common/Data/Text/Parsers.h"
#include "Common/StringUtils.h"
#include "Common/Thread/Promise.h"
#include "Common/Thread/ThreadManager.h"
#include "Common/UI/ViewGroup.h"
#include "Core/Config.h"
#include "Core/HLE/Plugins.h"
#include "Core/Loaders.h"
#include "Core/Util/PathUtil.h"
#include "Core/Util/PkgUnpack.h"
#include "UI/SwitchGameInfoScreen.h"
#include "UI/SwitchQuickMenu.h"

using namespace UI;
using SwitchUI::PAGE_MARGIN;
using SwitchUI::PageRow;
using SwitchUI::Text;

static constexpr GameInfoFlags INFO_FLAGS = GameInfoFlags::PARAM_SFO | GameInfoFlags::ICON | GameInfoFlags::PIC1 | GameInfoFlags::SIZE | GameInfoFlags::UNCOMPRESSED_SIZE | GameInfoFlags::SAVEDATA_SIZE;

SwitchGameInfoScreen::SwitchGameInfoScreen(const Path &gamePath) : UIBaseDialogScreen(gamePath) {
	// The game may have saved since the size was looked up.
	info_ = g_gameInfoCache->GetInfo(nullptr, gamePath_, INFO_FLAGS, &ready_, GameInfoFlags::SAVEDATA_SIZE);
}

void SwitchGameInfoScreen::update() {
	UIBaseDialogScreen::update();

	GameInfoFlags ready;
	g_gameInfoCache->GetInfo(nullptr, gamePath_, INFO_FLAGS, &ready);
	if (!installed_ && (ready & GameInfoFlags::PARAM_SFO)) {
		installed_ = std::make_shared<Installed>();
		// Homebrew reuses the IDs of real games.
		const std::string updateId = info_->region == GameRegion::HOMEBREW ? std::string() : info_->id;
		g_threadManager.EnqueueTask(new IndependentTask(TaskType::IO_BLOCKING, TaskPriority::NORMAL, [installed = installed_, id = info_->id, updateId, language = g_Config.sLanguageIni] {
			InstalledGameUpdate update;
			if (!updateId.empty() && FindInstalledGameUpdate(updateId, &update)) {
				installed->update = (update.appVer.empty() ? update.title : update.appVer) + " (" + NiceSizeFormat(update.sizeOnDisk) + ")";
			}
			for (const HLEPlugins::PluginInfo &plugin : HLEPlugins::FindPlugins(id, language)) {
				installed->plugins += (installed->plugins.empty() ? "" : ", ") + plugin.name;
			}
			installed->done = true;
		}));
	}
	const bool installed = installed_ && installed_->done;
	if (ready != ready_ || installed != installedShown_) {
		ready_ = ready;
		installedShown_ = installed;
		RecreateViews();
	}
}

void SwitchGameInfoScreen::CreateViews() {
	auto di = GetI18NCategory(I18NCat::DIALOG);
	auto ga = GetI18NCategory(I18NCat::GAME);

	LinearLayout *page = new LinearLayout(ORIENT_VERTICAL);
	page->SetSpacing(0.0f);
	root_ = page;

	const std::string title = info_->GetTitle();
	LinearLayout *header = page->Add(new LinearLayout(ORIENT_HORIZONTAL, PageRow(52.0f, 34.0f)));
	header->SetSpacing(18.0f);
	header->Add(SwitchUI::MenuBackButton([this] { TriggerFinish(DR_BACK); }));
	header->Add(SwitchUI::MenuTitle(Text("Game information"), title, new LinearLayoutParams(FILL_PARENT, 52.0f, 1.0f)));

	std::string kind = info_->fileType == IdentifiedFileType::PSP_PS1_PBP || info_->fileType == IdentifiedFileType::PSX_ISO ? "PS1" : "PSP";
	std::vector<SwitchUI::InfoRow> rows;
	if (ready_ & GameInfoFlags::PARAM_SFO) {
		if (info_->region != GameRegion::UNKNOWN) {
			kind += " - " + std::string(ga->T(GameRegionToString(info_->region)));
		}
		rows.push_back({std::string(Text("Game ID")), info_->id});
		const size_t version = info_->id_version.find('_');
		if (version != std::string::npos) {
			rows.push_back({std::string(Text("Version")), info_->id_version.substr(version + 1)});
		}
	}
	if (ready_ & GameInfoFlags::SIZE) {
		rows.push_back({std::string(Text("File size")), NiceSizeFormat(info_->gameSizeOnDisk)});
	}
	if ((ready_ & GameInfoFlags::UNCOMPRESSED_SIZE) && info_->gameSizeUncompressed != info_->gameSizeOnDisk) {
		rows.push_back({std::string(ga->T("Uncompressed")), NiceSizeFormat(info_->gameSizeUncompressed)});
	}
	if (ready_ & GameInfoFlags::SAVEDATA_SIZE) {
		if (info_->saveDataSize > 0) {
			rows.push_back({std::string(ga->T("SaveData")), NiceSizeFormat(info_->saveDataSize)});
		}
		if (info_->installDataSize > 0) {
			rows.push_back({std::string(Text("Installed data")), NiceSizeFormat(info_->installDataSize)});
		}
	}
	std::string played;
	if (g_Config.TimeTracker().GetPlayedTimeString(info_->id, &played)) {
		// "Time Played: 1h 2m 3s" is one text.
		const size_t colon = played.find(": ");
		if (colon != std::string::npos) {
			rows.push_back({played.substr(0, colon), played.substr(colon + 2)});
		} else {
			rows.push_back({played, ""});
		}
	}
	if (installedShown_) {
		if (!installed_->update.empty()) {
			rows.push_back({std::string(ga->T("Game update")), installed_->update});
		}
		if (!installed_->plugins.empty()) {
			rows.push_back({std::string(GetI18NCategory(I18NCat::SYSTEM)->T("Plugins")), installed_->plugins});
		}
	}
	rows.push_back({std::string(Text("Game file")), GetFriendlyPath(gamePath_), true});

	LinearLayout *body = page->Add(new LinearLayout(ORIENT_HORIZONTAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f, Margins(PAGE_MARGIN, 14, PAGE_MARGIN, 0))));
	body->SetSpacing(18.0f);
	body->Add(SwitchUI::GameCard(gamePath_, kind, title, info_->id, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
	body->Add(SwitchUI::InfoPanel(std::move(rows), new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f)));
	page->Add(SwitchUI::ButtonHints({{"B", std::string(di->T("Back"))}}))->ReplaceLayoutParams(PageRow(30.0f, 28.0f, 30.0f));
}
