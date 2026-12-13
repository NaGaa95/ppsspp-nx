// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "Common/Render/DrawBuffer.h"
#include "Common/UI/Context.h"
#include "Common/UI/View.h"
#include "UI/SwitchQuickMenu.h"
#include "UI/SwitchUIStyle.h"

namespace SwitchUI {

void ApplyTheme(UI::Theme &theme) {
	auto style = [](uint32_t text, uint32_t background) {
		UI::Style result;
		result.fgColor = text;
		result.background = UI::Drawable(background);
		return result;
	};
	theme.itemStyle = style(INK, Color(255, 255, 255, 12));
	theme.itemFocusedStyle = style(ON_INK, INK);
	theme.itemDownStyle = style(INK, TILE_SELECTED);
	theme.itemDisabledStyle = style(DISABLED, Color(255, 255, 255, 6));
	theme.headerStyle = style(SOFT, Color(0, 0, 0, 0));
	theme.collapsibleHeaderStyle = style(SOFT, Color(255, 255, 255, 12));
	theme.infoStyle = style(SOFT, Color(0, 0, 0, 0));
	theme.popupStyle = style(INK, POPUP);
	theme.popupTitleStyle = style(INK, POPUP);
	theme.tooltipStyle = style(INK, TILE);
	theme.backgroundColor = Color(10, 16, 28);
	theme.scrollbarColor = ACCENT;
	theme.popupSliderColor = SOFT;
	theme.popupSliderFocusedColor = ACCENT;
	theme.choiceRoundRadius = 14;
	theme.gamepadItems = true;
	theme.switchOnColor = ROW_SWITCH;
	theme.switchOffColor = SWITCH_OFF;
	theme.switchKnobColor = Color(255, 255, 255);
}

void DrawBackdrop(UIContext &dc) {
	dc.FillRect(UI::Drawable(Color(6, 11, 21, 160)), dc.GetBounds());
}

} // namespace SwitchUI
