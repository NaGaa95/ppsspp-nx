// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

class UIContext;
namespace UI {
struct Theme;
}

namespace SwitchUI {
void ApplyTheme(UI::Theme &theme);
void DrawBackdrop(UIContext &dc);
} // namespace SwitchUI
