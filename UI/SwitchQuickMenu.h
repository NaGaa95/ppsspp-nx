// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Common/Data/Text/I18n.h"
#include "Common/File/Path.h"
#include "Common/Render/Text/Font.h"
#include "Common/Render/TextureAtlas.h"
#include "Common/SwitchUIColors.h"
#include "Common/UI/View.h"
#include "Common/UI/ViewGroup.h"

class ManagedTexture;
class UIScreen;
namespace UI {
class TabHolder;
}

// Widgets of the in-game menu.
namespace SwitchUI {

constexpr float TILE_RADIUS = 22.0f;
constexpr float PAGE_MARGIN = 60.0f;
constexpr float PILL_HEIGHT = 60.0f;

inline UI::LinearLayoutParams *PageRow(UI::Size height, float top, float bottom = 0.0f) {
	return new UI::LinearLayoutParams(UI::FILL_PARENT, height, UI::Margins(PAGE_MARGIN, top, PAGE_MARGIN, bottom));
}

constexpr FontStyle MenuFont(int size) {
	return FontStyle(FontFamily::SansSerif, size, FontStyleFlags::Default);
}

// The launcher's translation of a text if it has one, or the one in category.
std::string_view Text(std::string_view english, I18NCat category = I18NCat::DIALOG);
std::string SlotName(int slot);

void DrawStrongText(UIContext &dc, const FontStyle &font, std::string_view text, const Bounds &bounds, uint32_t color, int align);
void DrawFocusRing(UIContext &dc, const Bounds &bounds, float radius);

struct MenuItem {
	ImageID icon;
	uint32_t color = BLUE;
	std::string title;
	std::function<std::string()> detail;
	std::function<float()> progress;
	std::function<bool()> toggled;
	std::function<bool()> enabled;
	std::function<void()> action;
};

class MenuTile : public UI::Clickable {
public:
	MenuTile(MenuItem item, UI::LayoutParams *layoutParams);
	void Draw(UIContext &dc) override;
	std::string DescribeText() const override { return item_.title; }

private:
	MenuItem item_;
	float position_ = 0.0f;
};

class MenuPill : public UI::Clickable {
public:
	MenuPill(MenuItem item, bool primary = false);
	void Draw(UIContext &dc) override;
	void GetContentDimensions(const UIContext &dc, float &w, float &h) const override;
	std::string DescribeText() const override { return item_.title; }
	float FullWidth(const UIContext &dc) const;
	// Only shows the icon, until it has focus.
	void SetCompact(bool compact) { compact_ = compact; }

private:
	MenuItem item_;
	bool primary_;
	bool compact_ = false;
	float position_ = 0.0f;
};

// Pills on the left, and one on the right. Those that don't fit only show their icons.
class PillRow : public UI::LinearLayout {
public:
	PillRow(std::vector<MenuPill *> left, MenuPill *right, UI::LayoutParams *layoutParams);
	void Measure(const UIContext &dc, UI::MeasureSpec horiz, UI::MeasureSpec vert) override;

private:
	std::vector<MenuPill *> left_;
	MenuPill *right_;
};

class SlotPictures {
public:
	explicit SlotPictures(std::string_view prefix);
	~SlotPictures();
	// Covers bounds, cutting off what doesn't fit. Returns false if there's no picture (yet).
	bool Draw(UIContext &dc, int slot, const Bounds &bounds, float radius, RoundCorners corners);
	void DeviceLost();
	void DeviceRestored(Draw::DrawContext *draw);

private:
	std::string prefix_;
	std::map<int, std::unique_ptr<ManagedTexture>> textures_;
};

// The current save state slot, on the menu's first page.
class StateCard : public UI::Clickable {
public:
	StateCard(std::string_view prefix, UI::LayoutParams *layoutParams);
	void Draw(UIContext &dc) override;
	bool Touch(const TouchInput &input) override;
	std::string DescribeText() const override { return title_; }
	void DeviceLost() override { pictures_.DeviceLost(); }
	void DeviceRestored(Draw::DrawContext *draw) override { pictures_.DeviceRestored(draw); }
	void Step(int direction);

	std::function<void()> onLoad;
	std::function<void()> onSave;
	std::function<void()> onOpen;

private:
	enum class Part { PICTURE, PREVIOUS, NEXT, LOAD, SAVE };
	void ClickInternal() override;
	void Refresh();
	float DrawAction(UIContext &dc, Part part, std::string_view key, std::string_view label, float right, float y);

	std::string prefix_;
	SlotPictures pictures_;
	std::string title_;
	std::string detail_;
	bool used_ = false;
	bool canLoad_ = false;
	std::map<Part, Bounds> parts_;
	Part touched_ = Part::PICTURE;
	bool touching_ = false;
};

// One slot on the save states page.
class StateTile : public UI::Clickable {
public:
	StateTile(std::string_view prefix, int slot, UI::LayoutParams *layoutParams);
	void Draw(UIContext &dc) override;
	void FocusChanged(UI::FocusFlags flags) override;
	std::string DescribeText() const override { return title_; }
	void DeviceLost() override { pictures_.DeviceLost(); }
	void DeviceRestored(Draw::DrawContext *draw) override { pictures_.DeviceRestored(draw); }

private:
	void ClickInternal() override;

	SlotPictures pictures_;
	int slot_;
	std::string title_;
	std::string detail_;
	bool used_;
};

// A game with its picture, as StateCard shows a state.
UI::View *GameCard(const Path &gamePath, std::string_view kind, std::string_view title, std::string_view id, UI::LayoutParams *layoutParams);

struct InfoRow {
	std::string label;
	std::string value;
	bool below = false;  // For a long value, which goes under the label.
};
UI::View *InfoPanel(std::vector<InfoRow> rows, UI::LayoutParams *layoutParams);

// detail goes after the title, in smaller text.
UI::View *MenuTitle(std::string_view title, std::string_view detail, UI::LayoutParams *layoutParams);
UI::Clickable *MenuBackButton(std::function<void()> back);

struct ButtonHint {
	const char *button;
	std::string text;
	std::function<std::string()> currentText;  // Instead of text, for one that changes.
};
UI::View *ButtonHints(std::vector<ButtonHint> hints);

// The frame of the screens with tabs. StyleTabs comes after the tabs are added.
UI::ViewGroup *TabbedPage(UIScreen *screen, const Path &gamePath, UI::TabHolder *tabs);
void StyleTabs(UI::ViewGroup *page, UI::TabHolder *tabs);

// The frame of the screens with two panes, which go in columns. menu, if any, is for a button that opens more.
UI::ViewGroup *TwoPanePage(UIScreen *screen, std::string_view title, std::function<void(UI::View *)> menu, UI::LinearLayout **columns);
void StylePanel(UI::LinearLayout *panel);

// A page over the game, which stays visible: a list on the left, and a header that more can be added to.
struct OverlayPage {
	UI::View *back;
	UI::LinearLayout *header;
	UI::ChoiceGroupList *list;
};
OverlayPage CreateOverlayPage(UIScreen *screen, UI::ViewGroup *root, std::string_view title);

} // namespace SwitchUI
