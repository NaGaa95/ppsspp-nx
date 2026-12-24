// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

#include <string>
#include <optional>

class Path;

namespace SwitchLauncher {

enum class Action { Launch, Restart, Quit, Unavailable };
struct Result {
	Action action = Action::Unavailable;
	std::string path;
	std::string mountIso;
	std::optional<bool> umdAutoboot;
	// Minus on the game (Switch 2): it starts with a GameShare session
	bool gameshare = false;
};

// Runs before the emulator owns a graphics context. All SDL textures are released
// before returning, so Mesa and the native renderer never share a live window.
// startError: why a HOME shortcut could not start its game, if that is how this got here.
Result Run(const std::string &startError);
void RecordLaunch(const Path &path);

} // namespace SwitchLauncher
