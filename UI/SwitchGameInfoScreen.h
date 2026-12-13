// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

#include <atomic>
#include <memory>
#include <string>

#include "Common/File/Path.h"
#include "Common/UI/UIScreen.h"
#include "UI/BaseScreens.h"
#include "UI/GameInfoCache.h"

// What there is to know about the running game, from the in-game menu.
class SwitchGameInfoScreen : public UIBaseDialogScreen {
public:
	explicit SwitchGameInfoScreen(const Path &gamePath);

	const char *tag() const override { return "GameInfo"; }
	bool LimitContentArea() const override { return false; }

protected:
	void CreateViews() override;
	void update() override;

private:
	// Needs the disk, so it's looked up on another thread.
	struct Installed {
		std::atomic<bool> done{};
		std::string update;
		std::string plugins;
	};

	std::shared_ptr<GameInfo> info_;
	GameInfoFlags ready_ = GameInfoFlags::EMPTY;
	std::shared_ptr<Installed> installed_;
	bool installedShown_ = false;
};
