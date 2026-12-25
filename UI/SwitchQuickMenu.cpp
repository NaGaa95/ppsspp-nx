// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include <algorithm>
#include <cmath>

#include "Common/Data/Color/RGBAUtil.h"
#include "Common/GPU/thin3d.h"
#include "Common/Input/InputState.h"
#include "Common/Input/KeyCodes.h"
#include "Common/Math/math_util.h"
#include "Common/Render/DrawBuffer.h"
#include "Common/Render/ManagedTexture.h"
#include "Common/StringUtils.h"
#include "Common/UI/Context.h"
#include "Common/UI/PopupScreens.h"
#include "Common/UI/Root.h"
#include "Common/UI/ScreenManager.h"
#include "Common/UI/ScrollView.h"
#include "Common/UI/TabHolder.h"
#include "Common/UI/UIScreen.h"
#include "Core/Config.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/RetroAchievements.h"
#include "Core/SaveState.h"
#include "Core/System.h"
#include "UI/GameInfoCache.h"
#include "UI/SwitchQuickMenu.h"

namespace SwitchUI {

using namespace UI;

static float Approach(float value, bool on) {
	const float target = on ? 1.0f : 0.0f;
	const float next = value + (target - value) * 0.3f;
	return fabsf(target - next) < 0.01f ? target : next;
}

std::string_view Text(std::string_view english, I18NCat category) {
	const auto launcher = GetI18NCategory(I18NCat::MAINMENU);
	const auto &values = launcher->GetMap();
	const auto found = values.find("NX." + std::string(english));
	if (found != values.end()) {
		return found->second.text;
	}
	return GetI18NCategory(category)->T(english);
}

std::string SlotName(int slot) {
	return ApplySafeSubstitutions(GetI18NCategory(I18NCat::DIALOG)->T("Slot %1"), slot + 1);
}

void DrawStrongText(UIContext &dc, const FontStyle &font, std::string_view text, const Bounds &bounds, uint32_t color, int align) {
	// The system font comes in one weight.
	dc.DrawTextRectSqueeze(font, text, bounds, color, align);
	dc.DrawTextRectSqueeze(font, text, bounds.Offset(0.6f, 0.0f), color, align);
}

void DrawFocusRing(UIContext &dc, const Bounds &bounds, float radius) {
	dc.Draw()->DrawRoundRect(bounds.Expand(3.0f), radius + 3.0f, INK, RoundRectStyle::OutlineThick);
}

static void DrawIcon(UIContext &dc, ImageID icon, float x, float y, float size, uint32_t color) {
	float w, h;
	if (dc.Draw()->MeasureImage(icon, &w, &h) && w > 0.0f) {
		dc.Draw()->DrawImage(icon, x, y, size / w, color, ALIGN_CENTER);
	}
}

static void DrawPanel(UIContext &dc, const Bounds &bounds, float radius, bool focused, bool down) {
	uint32_t color = focused ? TILE_FOCUSED : TILE;
	if (down) {
		color = colorBlend(INK, color, 0.12f);
	}
	dc.Draw()->DrawRoundRect(bounds, radius, color);
	if (focused) {
		DrawFocusRing(dc, bounds, radius);
	}
}

MenuTile::MenuTile(MenuItem item, LayoutParams *layoutParams) : Clickable(layoutParams), item_(std::move(item)) {
	if (item_.enabled) {
		SetEnabledFunc(item_.enabled);
	}
	if (item_.toggled) {
		position_ = item_.toggled() ? 1.0f : 0.0f;
	}
	OnClick.Add([this](EventParams &) { item_.action(); });
}

void MenuTile::Draw(UIContext &dc) {
	const bool enabled = IsEnabled();
	const float alpha = enabled ? 1.0f : 0.4f;
	DrawPanel(dc, bounds_, TILE_RADIUS, HasFocus(), down_);

	const float margin = 22.0f;
	const Bounds inner = bounds_.Inset(margin, margin);
	DrawIcon(dc, item_.icon, inner.x + 17.0f, inner.y + 18.0f, 44.0f, alphaMul(item_.color, alpha));
	if (item_.toggled) {
		position_ = Approach(position_, item_.toggled());
		DrawSwitch(dc, Bounds(inner.x2() - 60.0f, inner.y, 60.0f, 34.0f), position_, TILE_SWITCH, alpha);
	}

	float bottom = inner.y2();
	if (item_.progress) {
		const Bounds bar(inner.x, bottom - 6.0f, inner.w, 6.0f);
		const float done = std::clamp(item_.progress(), 0.0f, 1.0f);
		dc.Draw()->DrawRoundRect(bar, 3.0f, SWITCH_OFF);
		if (done > 0.0f) {
			dc.Draw()->DrawRoundRect(Bounds(bar.x, bar.y, std::max(bar.w * done, bar.h), bar.h), 3.0f, item_.color);
		}
		bottom -= 14.0f;
	}
	const std::string detail = item_.detail ? item_.detail() : "";
	if (!detail.empty()) {
		dc.DrawTextRectSqueeze(MenuFont(17), detail, Bounds(inner.x, bottom - 22.0f, inner.w, 22.0f), alphaMul(SOFT, alpha), ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
		bottom -= 24.0f;
	}
	DrawStrongText(dc, MenuFont(23), item_.title, Bounds(inner.x, inner.y + 44.0f, inner.w, bottom - inner.y - 44.0f), alphaMul(INK, alpha), ALIGN_LEFT | ALIGN_BOTTOM | FLAG_WRAP_TEXT);
}

MenuPill::MenuPill(MenuItem item, bool primary) : Clickable(new LinearLayoutParams(WRAP_CONTENT, PILL_HEIGHT)), item_(std::move(item)), primary_(primary) {
	if (item_.enabled) {
		SetEnabledFunc(item_.enabled);
	}
	if (item_.toggled) {
		position_ = item_.toggled() ? 1.0f : 0.0f;
	}
	OnClick.Add([this](EventParams &) { item_.action(); });
}

constexpr float PILL_PADDING = 24.0f;
constexpr float PILL_ICON = 28.0f;
constexpr float PILL_SWITCH = 44.0f;

float MenuPill::FullWidth(const UIContext &dc) const {
	float w, h;
	dc.MeasureText(MenuFont(20), 1.0f, 1.0f, item_.title, &w, &h);
	return ceilf(w) + PILL_PADDING * 2.0f + PILL_ICON + 10.0f + (item_.toggled ? PILL_SWITCH + 14.0f : 0.0f);
}

void MenuPill::GetContentDimensions(const UIContext &dc, float &w, float &h) const {
	h = PILL_HEIGHT;
	w = compact_ && !HasFocus() ? PILL_HEIGHT : FullWidth(dc);
}

void MenuPill::Draw(UIContext &dc) {
	const bool enabled = IsEnabled();
	const float alpha = enabled ? 1.0f : 0.4f;
	const float radius = bounds_.h * 0.5f;
	if (primary_ && enabled) {
		dc.Draw()->DrawRoundRect(bounds_, radius, down_ ? colorBlend(INK, ACCENT, 0.3f) : ACCENT);
		if (HasFocus()) {
			DrawFocusRing(dc, bounds_, radius);
		}
	} else {
		DrawPanel(dc, bounds_, radius, HasFocus(), down_);
	}

	const uint32_t color = alphaMul(primary_ && enabled ? ON_ACCENT : INK, alpha);
	if (item_.toggled) {
		position_ = Approach(position_, item_.toggled());
	}
	if (compact_ && !HasFocus()) {
		const bool on = item_.toggled && item_.toggled();
		DrawIcon(dc, item_.icon, bounds_.centerX(), bounds_.centerY(), PILL_ICON, on ? GREEN : color);
		return;
	}
	float x = bounds_.x + PILL_PADDING;
	DrawIcon(dc, item_.icon, x + PILL_ICON * 0.5f, bounds_.centerY(), PILL_ICON, color);
	x += PILL_ICON + 10.0f;
	float right = bounds_.x2() - PILL_PADDING;
	if (item_.toggled) {
		DrawSwitch(dc, Bounds(right - PILL_SWITCH, bounds_.centerY() - 13.0f, PILL_SWITCH, 26.0f), position_, TILE_SWITCH, alpha);
		right -= PILL_SWITCH + 14.0f;
	}
	const Bounds text(x, bounds_.y, right - x + 1.0f, bounds_.h);
	if (primary_) {
		DrawStrongText(dc, MenuFont(20), item_.title, text, color, ALIGN_LEFT | ALIGN_VCENTER);
	} else {
		dc.DrawTextRectSqueeze(MenuFont(20), item_.title, text, color, ALIGN_LEFT | ALIGN_VCENTER);
	}
}

PillRow::PillRow(std::vector<MenuPill *> left, MenuPill *right, LayoutParams *layoutParams)
	: LinearLayout(ORIENT_HORIZONTAL, layoutParams), left_(std::move(left)), right_(right) {
	SetSpacing(14.0f);
	for (MenuPill *pill : left_) {
		Add(pill);
	}
	Add(new Spacer(0.0f, new LinearLayoutParams(1.0f)));
	if (right_) {
		Add(right_);
	}
}

void PillRow::Measure(const UIContext &dc, MeasureSpec horiz, MeasureSpec vert) {
	float total = 14.0f + (right_ ? right_->FullWidth(dc) : 0.0f);
	for (MenuPill *pill : left_) {
		pill->SetCompact(false);
		total += pill->FullWidth(dc) + 14.0f;
	}
	// One of the small ones at a time grows to its full width, when it gets focus.
	float widest = 0.0f;
	for (size_t i = left_.size(); i > 1 && horiz.type != UNSPECIFIED && total + widest > horiz.size; i--) {
		const float saved = left_[i - 1]->FullWidth(dc) - PILL_HEIGHT;
		left_[i - 1]->SetCompact(true);
		total -= saved;
		widest = std::max(widest, saved);
	}
	LinearLayout::Measure(dc, horiz, vert);
}

SlotPictures::SlotPictures(std::string_view prefix) : prefix_(prefix) {}
SlotPictures::~SlotPictures() {}

// Draws the texture bound to slot 0 in a rounded rectangle, with smooth edges.
static void DrawRoundTexture(DrawBuffer *draw, const Bounds &bounds, float radius, RoundCorners corners, const Bounds &uv) {
	struct Edge {
		float x, y, nx, ny;
	};
	std::vector<Edge> edges;
	const struct {
		RoundCorners corner;
		float x, y, start;
	} turns[4] = {
		{RoundCorners::TopLeft, bounds.x, bounds.y, 180.0f},
		{RoundCorners::TopRight, bounds.x2(), bounds.y, 270.0f},
		{RoundCorners::BottomRight, bounds.x2(), bounds.y2(), 0.0f},
		{RoundCorners::BottomLeft, bounds.x, bounds.y2(), 90.0f},
	};
	constexpr int STEPS = 8;
	for (const auto &turn : turns) {
		const float sx = turn.x == bounds.x ? 1.0f : -1.0f;
		const float sy = turn.y == bounds.y ? 1.0f : -1.0f;
		if (!(corners & turn.corner)) {
			edges.push_back({turn.x, turn.y, -sx, -sy});
			continue;
		}
		for (int i = 0; i <= STEPS; i++) {
			const float angle = (turn.start + 90.0f * i / STEPS) * (PI / 180.0f);
			const float nx = cosf(angle), ny = sinf(angle);
			edges.push_back({turn.x + (sx + nx) * radius, turn.y + (sy + ny) * radius, nx, ny});
		}
	}
	auto vertex = [&](float x, float y, uint32_t color) {
		draw->V(x, y, color, uv.x + (x - bounds.x) / bounds.w * uv.w, uv.y + (y - bounds.y) / bounds.h * uv.h);
	};
	constexpr float FADE = 0.5f;
	for (size_t i = 0; i < edges.size(); i++) {
		const Edge &a = edges[i], &b = edges[(i + 1) % edges.size()];
		const float ax = a.x - a.nx * FADE, ay = a.y - a.ny * FADE, bx = b.x - b.nx * FADE, by = b.y - b.ny * FADE;
		const float oax = a.x + a.nx * FADE, oay = a.y + a.ny * FADE, obx = b.x + b.nx * FADE, oby = b.y + b.ny * FADE;
		vertex(bounds.centerX(), bounds.centerY(), 0xFFFFFFFF);
		vertex(ax, ay, 0xFFFFFFFF);
		vertex(bx, by, 0xFFFFFFFF);
		vertex(ax, ay, 0xFFFFFFFF);
		vertex(oax, oay, 0x00FFFFFF);
		vertex(obx, oby, 0x00FFFFFF);
		vertex(ax, ay, 0xFFFFFFFF);
		vertex(obx, oby, 0x00FFFFFF);
		vertex(bx, by, 0xFFFFFFFF);
	}
}

// Covers bounds, cutting off what doesn't fit. Returns false if there's no picture.
static bool DrawPicture(UIContext &dc, Draw::Texture *picture, const Bounds &bounds, float radius, RoundCorners corners) {
	if (!picture || bounds.w <= 0.0f || bounds.h <= 0.0f) {
		return false;
	}
	Bounds uv(0.0f, 0.0f, 1.0f, 1.0f);
	const float aspect = (float)picture->Width() / (float)picture->Height();
	const float shape = bounds.w / bounds.h;
	if (aspect > shape) {
		uv.w = shape / aspect;
		uv.x = (1.0f - uv.w) * 0.5f;
	} else {
		uv.h = aspect / shape;
		uv.y = (1.0f - uv.h) * 0.5f;
	}
	dc.Flush();
	dc.GetDrawContext()->BindTexture(0, picture);
	DrawRoundTexture(dc.Draw(), bounds, radius, corners, uv);
	dc.Flush();
	dc.RebindTexture();
	return true;
}

bool SlotPictures::Draw(UIContext &dc, int slot, const Bounds &bounds, float radius, RoundCorners corners) {
	std::unique_ptr<ManagedTexture> &texture = textures_[slot];
	if (!texture) {
		const Path path = SaveState::GenerateSaveSlotPath(prefix_, slot, SaveState::SCREENSHOT_EXTENSION);
		texture = std::make_unique<ManagedTexture>(dc.GetDrawContext(), path.c_str(), ImageFileType::DETECT);
	}
	return DrawPicture(dc, texture->GetTexture(), bounds, radius, corners);
}

void SlotPictures::DeviceLost() {
	for (auto &[slot, texture] : textures_) {
		texture->DeviceLost();
	}
}

void SlotPictures::DeviceRestored(Draw::DrawContext *draw) {
	for (auto &[slot, texture] : textures_) {
		texture->DeviceRestored(draw);
	}
}

static std::string SlotDetail(std::string_view prefix, int slot) {
	std::string detail = SaveState::GetSlotDateAsString(prefix, slot);
	if (slot == g_Config.iAutoLoadSaveState - 3) {
		detail += " (" + std::string(GetI18NCategory(I18NCat::SYSTEM)->T("Auto load savestate")) + ")";
	}
	return detail;
}

static std::string SlotTitle(std::string_view prefix, int slot) {
	const std::string name = SaveState::GetSlotCustomName(prefix, slot);
	return name.empty() ? SlotName(slot) : SlotName(slot) + " - " + name;
}

StateCard::StateCard(std::string_view prefix, LayoutParams *layoutParams) : Clickable(layoutParams), prefix_(prefix), pictures_(prefix) {
	g_Config.iCurrentStateSlot = std::clamp(g_Config.iCurrentStateSlot, 0, g_Config.iSaveStateSlotCount - 1);
	Refresh();
}

void StateCard::Refresh() {
	const int slot = g_Config.iCurrentStateSlot;
	used_ = SaveState::HasSaveInSlot(prefix_, slot);
	canLoad_ = used_ && !Achievements::HardcoreModeActive();
	title_ = SlotTitle(prefix_, slot);
	detail_ = used_ ? SlotDetail(prefix_, slot) : std::string(Text("Empty"));
}

void StateCard::Step(int direction) {
	const int count = g_Config.iSaveStateSlotCount;
	if (count > 1) {
		g_Config.iCurrentStateSlot = (g_Config.iCurrentStateSlot + direction + count) % count;
		Refresh();
		PlayUISound(UISound::SELECT);
	}
}

bool StateCard::Touch(const TouchInput &input) {
	if (input.flags & TouchInputFlags::DOWN) {
		touched_ = Part::PICTURE;
		for (const auto &[part, area] : parts_) {
			if (area.Expand(8.0f).Contains(input.x, input.y)) {
				touched_ = part;
			}
		}
	}
	touching_ = true;
	const bool result = Clickable::Touch(input);
	touching_ = false;
	return result;
}

void StateCard::ClickInternal() {
	// The pad has other buttons for the rest.
	const Part part = touching_ ? touched_ : Part::PICTURE;
	if (part != Part::PREVIOUS && part != Part::NEXT) {
		PlayUISound(UISound::CONFIRM);
	}
	switch (part) {
	case Part::PREVIOUS: Step(-1); break;
	case Part::NEXT: Step(1); break;
	case Part::LOAD: onLoad(); break;
	case Part::SAVE: onSave(); break;
	case Part::PICTURE: onOpen(); break;
	}
}

static void DrawButtonGlyph(UIContext &dc, const Bounds &bounds, std::string_view button, uint32_t background, uint32_t color) {
	dc.Draw()->DrawRoundRect(bounds, bounds.h * 0.5f, background);
	const FontStyle font = MenuFont((int)(bounds.h * 0.58f));
	dc.DrawText(font, button, bounds.centerX(), bounds.centerY(), color, ALIGN_CENTER);
	dc.DrawText(font, button, bounds.centerX() + 0.5f, bounds.centerY(), color, ALIGN_CENTER);
}

float StateCard::DrawAction(UIContext &dc, Part part, std::string_view key, std::string_view label, float right, float y) {
	float w, h;
	dc.MeasureText(MenuFont(19), 1.0f, 1.0f, label, &w, &h);
	w = std::min(ceilf(w), (bounds_.w - 360.0f) * 0.5f);
	const Bounds pill(right - w - 72.0f, y - 25.0f, w + 72.0f, 50.0f);
	dc.Draw()->DrawRoundRect(pill, 25.0f, down_ && touched_ == part && !HasFocus() ? ACCENT : Color(41, 58, 86));
	DrawButtonGlyph(dc, Bounds(pill.x + 18.0f, y - 13.0f, 26.0f, 26.0f), key, INK, ON_INK);
	dc.DrawTextRectSqueeze(MenuFont(19), label, Bounds(pill.x + 53.0f, pill.y, w + 1.0f, pill.h), INK, ALIGN_LEFT | ALIGN_VCENTER);
	parts_[part] = pill;
	return pill.x - 10.0f;
}

void StateCard::Draw(UIContext &dc) {
	auto di = GetI18NCategory(I18NCat::DIALOG);
	const bool focused = HasFocus();
	const float strip = std::clamp(bounds_.h - bounds_.w * (272.0f / 480.0f), 102.0f, 136.0f);
	const Bounds picture(bounds_.x, bounds_.y, bounds_.w, bounds_.h - strip);

	dc.Draw()->DrawRoundRect(bounds_, TILE_RADIUS, focused ? TILE_FOCUSED : TILE);
	if (!used_ || !pictures_.Draw(dc, g_Config.iCurrentStateSlot, picture, TILE_RADIUS, RoundCorners::Top)) {
		dc.Draw()->DrawRoundRect(picture, TILE_RADIUS, Color(9, 16, 29, 200), RoundRectStyle::Filled, RoundCorners::Top);
		DrawIcon(dc, ImageID("I_QM_SAVE"), picture.centerX(), picture.centerY(), 64.0f, alphaMul(SOFT, 0.5f));
	}
	if (focused) {
		DrawFocusRing(dc, bounds_, TILE_RADIUS);
	}

	parts_.clear();
	if (g_Config.iSaveStateSlotCount > 1) {
		const Bounds left(bounds_.x + 18.0f, bounds_.y + 18.0f, 40.0f, 40.0f);
		const Bounds right(bounds_.x2() - 58.0f, left.y, 40.0f, 40.0f);
		DrawButtonGlyph(dc, left, "L", Color(8, 14, 26, 225), INK);
		DrawButtonGlyph(dc, right, "R", Color(8, 14, 26, 225), INK);
		parts_[Part::PREVIOUS] = left;
		parts_[Part::NEXT] = right;
	}

	const float middle = bounds_.y2() - strip * 0.5f;
	float right = bounds_.x2() - 22.0f;
	if (SaveState::IsSlotSavePending(prefix_, g_Config.iCurrentStateSlot)) {
		DrawIcon(dc, ImageID("I_QM_SAVE"), right - 20.0f, middle, 28.0f, SOFT);
		right -= 50.0f;
	} else {
		if (canLoad_) {
			right = DrawAction(dc, Part::LOAD, "Y", di->T("Load"), right, middle);
		}
		right = DrawAction(dc, Part::SAVE, "X", di->T("Save"), right, middle);
	}

	const Bounds text(bounds_.x + 24.0f, middle - 40.0f, right - bounds_.x - 34.0f, 22.0f);
	if (PSP_CoreParameter().compat.flags().SaveStatesNotRecommended) {
		dc.DrawTextRectSqueeze(MenuFont(17), GetI18NCategory(I18NCat::PAUSE)->T("Using save states is not recommended in this game"), text, ORANGE, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
	} else {
		dc.DrawTextRectSqueeze(MenuFont(17), Text("Save states", I18NCat::SAVEDATA), text, SOFT, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
	}
	DrawStrongText(dc, MenuFont(25), title_, Bounds(text.x, text.y + 23.0f, text.w, 32.0f), INK, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
	dc.DrawTextRectSqueeze(MenuFont(17), detail_, Bounds(text.x, text.y + 57.0f, text.w, 22.0f), SOFT, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
}

StateTile::StateTile(std::string_view prefix, int slot, LayoutParams *layoutParams) : Clickable(layoutParams), pictures_(prefix), slot_(slot) {
	used_ = SaveState::HasSaveInSlot(prefix, slot);
	title_ = SlotTitle(prefix, slot);
	detail_ = used_ ? SlotDetail(prefix, slot) : std::string(Text("Empty"));
}

void StateTile::FocusChanged(FocusFlags flags) {
	Clickable::FocusChanged(flags);
	if (flags & FocusFlags::GOT_FOCUS) {
		g_Config.iCurrentStateSlot = slot_;
	}
}

void StateTile::ClickInternal() {
	g_Config.iCurrentStateSlot = slot_;
}

void StateTile::Draw(UIContext &dc) {
	const bool current = g_Config.iCurrentStateSlot == slot_;
	const Bounds tile = bounds_.Inset(6.0f, 6.0f);
	dc.Draw()->DrawRoundRect(tile, 18.0f, HasFocus() ? TILE_FOCUSED : TILE);
	if (used_) {
		const float strip = 50.0f;
		const Bounds picture(tile.x, tile.y, tile.w, tile.h - strip);
		if (!pictures_.Draw(dc, slot_, picture, 18.0f, RoundCorners::Top)) {
			DrawIcon(dc, ImageID("I_QM_SAVE"), picture.centerX(), picture.centerY(), 48.0f, alphaMul(SOFT, 0.5f));
		}
		const Bounds text(tile.x + 18.0f, tile.y2() - strip, tile.w - 36.0f, strip);
		float titleWidth, height;
		dc.MeasureText(MenuFont(19), 1.0f, 1.0f, title_, &titleWidth, &height);
		titleWidth = std::min(ceilf(titleWidth) + 2.0f, text.w * 0.6f);
		DrawStrongText(dc, MenuFont(19), title_, Bounds(text.x, text.y, titleWidth, text.h), INK, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
		const float left = text.x + titleWidth + 12.0f;
		dc.DrawTextRectSqueeze(MenuFont(16), detail_, Bounds(left, text.y, text.x2() - left, text.h), SOFT, ALIGN_RIGHT | ALIGN_VCENTER);
	} else {
		dc.Draw()->DrawRoundRect(tile, 18.0f, alphaMul(SOFT, 0.45f), RoundRectStyle::OutlineThin);
		dc.DrawTextRectSqueeze(MenuFont(19), title_, Bounds(tile.x + 18.0f, tile.centerY() - 28.0f, tile.w - 36.0f, 28.0f), SOFT, ALIGN_CENTER);
		dc.DrawTextRectSqueeze(MenuFont(17), detail_, Bounds(tile.x + 18.0f, tile.centerY(), tile.w - 36.0f, 26.0f), alphaMul(SOFT, 0.75f), ALIGN_CENTER);
	}
	if (HasFocus()) {
		DrawFocusRing(dc, tile, 18.0f);
	} else if (current) {
		dc.Draw()->DrawRoundRect(tile.Expand(3.0f), 21.0f, ACCENT, RoundRectStyle::OutlineThick);
	}
}

class GameCardView final : public InertView {
public:
	GameCardView(const Path &gamePath, std::string_view kind, std::string_view title, std::string_view id, LayoutParams *layoutParams)
		: InertView(layoutParams), gamePath_(gamePath), kind_(kind), title_(title), id_(id) {}
	void GetContentDimensions(const UIContext &, float &w, float &h) const override { w = h = 0.0f; }
	std::string DescribeText() const override { return title_; }

	void Draw(UIContext &dc) override {
		constexpr float strip = 110.0f;
		const Bounds picture(bounds_.x, bounds_.y, bounds_.w, bounds_.h - strip);
		dc.Draw()->DrawRoundRect(bounds_, TILE_RADIUS, TILE);
		const std::shared_ptr<GameInfo> info = g_gameInfoCache->GetInfo(dc.GetDrawContext(), gamePath_, GameInfoFlags::ICON | GameInfoFlags::PIC1);
		Draw::Texture *texture = info->pic1.texture ? info->pic1.texture : info->icon.texture;
		if (!DrawPicture(dc, texture, picture, TILE_RADIUS, RoundCorners::Top)) {
			dc.Draw()->DrawRoundRect(picture, TILE_RADIUS, Color(9, 16, 29, 200), RoundRectStyle::Filled, RoundCorners::Top);
			DrawIcon(dc, ImageID("I_QM_DISC"), picture.centerX(), picture.centerY(), 64.0f, alphaMul(SOFT, 0.5f));
		}
		const Bounds text(bounds_.x + 24.0f, picture.y2() + 15.0f, bounds_.w - 48.0f, 22.0f);
		dc.DrawTextRectSqueeze(MenuFont(17), kind_, text, SOFT, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
		DrawStrongText(dc, MenuFont(25), title_, Bounds(text.x, text.y + 23.0f, text.w, 32.0f), INK, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
		dc.DrawTextRectSqueeze(MenuFont(17), id_, Bounds(text.x, text.y + 57.0f, text.w, 22.0f), SOFT, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
	}

private:
	Path gamePath_;
	std::string kind_;
	std::string title_;
	std::string id_;
};

View *GameCard(const Path &gamePath, std::string_view kind, std::string_view title, std::string_view id, LayoutParams *layoutParams) {
	return new GameCardView(gamePath, kind, title, id, layoutParams);
}

class InfoPanelView final : public InertView {
public:
	InfoPanelView(std::vector<InfoRow> rows, LayoutParams *layoutParams) : InertView(layoutParams), rows_(std::move(rows)) {}
	void GetContentDimensions(const UIContext &, float &w, float &h) const override { w = h = 0.0f; }
	std::string DescribeText() const override {
		std::string text;
		for (const InfoRow &row : rows_) {
			text += row.label + ": " + row.value + "\n";
		}
		return text;
	}

	void Draw(UIContext &dc) override {
		dc.Draw()->DrawRoundRect(bounds_, TILE_RADIUS, TILE);
		float lines = 0.0f;
		for (const InfoRow &row : rows_) {
			lines += row.below ? 2.0f : 1.0f;
		}
		const Bounds list = bounds_.Inset(14.0f, 12.0f);
		const float height = std::min(50.0f, list.h / std::max(1.0f, lines));
		dc.Draw()->DrawRoundRect(Bounds(list.x, list.y, list.w, height * lines), 14.0f, Color(255, 255, 255, 12));
		float y = list.y;
		for (const InfoRow &row : rows_) {
			const Bounds line(list.x + 16.0f, y, list.w - 32.0f, height);
			float width, textHeight;
			dc.MeasureText(MenuFont(20), 1.0f, 1.0f, row.label, &width, &textHeight);
			width = std::min(ceilf(width) + 2.0f, line.w * (row.below ? 1.0f : 0.6f));
			dc.DrawTextRectSqueeze(MenuFont(20), row.label, Bounds(line.x, line.y, width, line.h), INK, ALIGN_LEFT | ALIGN_VCENTER);
			if (row.below) {
				dc.DrawTextRect(MenuFont(16), row.value, Bounds(line.x, line.y + height * 0.8f, line.w, line.h), SOFT, ALIGN_LEFT | FLAG_WRAP_TEXT);
			} else {
				const float left = line.x + width + 20.0f;
				dc.DrawTextRectSqueeze(MenuFont(20), row.value, Bounds(left, line.y, line.x2() - left, line.h), SOFT, ALIGN_RIGHT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
			}
			y += row.below ? height * 2.0f : height;
		}
	}

private:
	std::vector<InfoRow> rows_;
};

View *InfoPanel(std::vector<InfoRow> rows, LayoutParams *layoutParams) {
	return new InfoPanelView(std::move(rows), layoutParams);
}

class TitleView final : public InertView {
public:
	TitleView(std::string_view title, std::string_view detail, LayoutParams *layoutParams) : InertView(layoutParams), title_(title), detail_(detail) {}
	void GetContentDimensions(const UIContext &dc, float &w, float &h) const override {
		w = 0.0f;
		h = 52.0f;
	}
	void Draw(UIContext &dc) override {
		float w, h;
		dc.MeasureText(MenuFont(32), 1.0f, 1.0f, title_, &w, &h);
		w = std::min(ceilf(w) + 2.0f, detail_.empty() ? bounds_.w : bounds_.w * 0.75f);
		DrawStrongText(dc, MenuFont(32), title_, Bounds(bounds_.x, bounds_.y, w, bounds_.h), INK, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
		if (!detail_.empty()) {
			const float x = bounds_.x + w + 18.0f;
			dc.DrawTextRectSqueeze(MenuFont(20), detail_, Bounds(x, bounds_.y + 5.0f, bounds_.x2() - x, bounds_.h - 5.0f), SOFT, ALIGN_LEFT | ALIGN_VCENTER | FLAG_ELLIPSIZE_TEXT);
		}
	}
	std::string DescribeText() const override { return title_; }

private:
	std::string title_;
	std::string detail_;
};

View *MenuTitle(std::string_view title, std::string_view detail, LayoutParams *layoutParams) {
	return new TitleView(title, detail, layoutParams);
}

class BackButton final : public Clickable {
public:
	explicit BackButton(std::function<void()> back) : Clickable(new LinearLayoutParams(52.0f, 52.0f)), back_(std::move(back)) {
		OnClick.Add([this](EventParams &) { back_(); });
	}
	// The pad has a button for it.
	bool CanBeFocused() const override { return false; }
	void Draw(UIContext &dc) override {
		DrawPanel(dc, bounds_, bounds_.h * 0.5f, false, down_);
		DrawIcon(dc, ImageID("I_QM_BACK"), bounds_.centerX() - 1.0f, bounds_.centerY(), 30.0f, INK);
	}
	std::string DescribeText() const override { return std::string(GetI18NCategory(I18NCat::DIALOG)->T("Back")); }

private:
	std::function<void()> back_;
};

Clickable *MenuBackButton(std::function<void()> back) {
	return new BackButton(std::move(back));
}

class HintsView final : public InertView {
public:
	explicit HintsView(std::vector<ButtonHint> hints) : InertView(new LinearLayoutParams(FILL_PARENT, 30.0f)), hints_(std::move(hints)) {}
	void GetContentDimensions(const UIContext &, float &w, float &h) const override {
		w = 500.0f;
		h = 30.0f;
	}
	std::string DescribeText() const override { return ""; }
	void Draw(UIContext &dc) override {
		float x = bounds_.x2();
		for (auto hint = hints_.rbegin(); hint != hints_.rend(); ++hint) {
			const std::string text = hint->currentText ? hint->currentText() : hint->text;
			float w, h;
			dc.MeasureText(MenuFont(18), 1.0f, 1.0f, text, &w, &h);
			x -= ceilf(w);
			dc.DrawText(MenuFont(18), text, x, bounds_.centerY(), SOFT, ALIGN_LEFT | ALIGN_VCENTER);
			const float glyph = strlen(hint->button) > 1 ? 38.0f : 26.0f;
			x -= glyph + 10.0f;
			DrawButtonGlyph(dc, Bounds(x, bounds_.centerY() - 13.0f, glyph, 26.0f), hint->button, INK, ON_INK);
			x -= 26.0f;
		}
	}

private:
	std::vector<ButtonHint> hints_;
};

View *ButtonHints(std::vector<ButtonHint> hints) {
	return new HintsView(std::move(hints));
}

// Whether the game has settings of its own, or uses those of all games.
class GameConfigSelector final : public Clickable {
public:
	GameConfigSelector(ScreenManager *screenManager, const Path &gamePath)
		: Clickable(new LinearLayoutParams(WRAP_CONTENT, 52.0f)), screenManager_(screenManager), gamePath_(gamePath),
		  gameSpecific_(g_Config.HasGameConfig(g_paramSFO.GetDiscID())) {
		labels_[0] = Text("This game");
		labels_[1] = Text("All games");
	}

	void GetContentDimensions(const UIContext &dc, float &w, float &h) const override {
		w = INSET * 2.0f + LabelWidth(dc, 0) + LabelWidth(dc, 1);
		h = 52.0f;
	}

	bool CanMoveFocus(FocusMove direction) const override { return direction != FocusMove::LEFT && direction != FocusMove::RIGHT; }

	bool Key(const KeyInput &key) override {
		if (HasFocus() && IsDPadKey(key) && (key.keyCode == NKCODE_DPAD_LEFT || key.keyCode == NKCODE_DPAD_RIGHT)) {
			if ((key.flags & KeyInputFlags::DOWN) && !(key.flags & KeyInputFlags::IS_REPEAT)) {
				Choose(key.keyCode == NKCODE_DPAD_LEFT);
			}
			return true;
		}
		return Clickable::Key(key);
	}

	bool Touch(const TouchInput &input) override {
		touching_ = true;
		touchX_ = input.x;
		const bool result = Clickable::Touch(input);
		touching_ = false;
		return result;
	}

	void Draw(UIContext &dc) override {
		const float radius = bounds_.h * 0.5f;
		dc.Draw()->DrawRoundRect(bounds_, radius, TILE);
		if (HasFocus()) {
			DrawFocusRing(dc, bounds_, radius);
		}
		const int selected = gameSpecific_ ? 0 : 1;
		middle_ = bounds_.x + INSET + LabelWidth(dc, 0);
		for (int i = 0; i < 2; i++) {
			const Bounds label(i == 0 ? bounds_.x + INSET : middle_, bounds_.y + INSET, LabelWidth(dc, i), bounds_.h - INSET * 2.0f);
			if (i == selected) {
				dc.Draw()->DrawRoundRect(label, label.h * 0.5f, INK);
			}
			dc.DrawText(MenuFont(18), labels_[i], label.centerX(), label.centerY(), i == selected ? ON_INK : SOFT, ALIGN_CENTER);
		}
	}

	std::string DescribeText() const override { return labels_[gameSpecific_ ? 0 : 1]; }

private:
	static constexpr float INSET = 5.0f;

	float LabelWidth(const UIContext &dc, int index) const {
		float w, h;
		dc.MeasureText(MenuFont(18), 1.0f, 1.0f, labels_[index], &w, &h);
		return ceilf(w) + 44.0f;
	}

	void ClickInternal() override {
		Choose(touching_ ? touchX_ < middle_ : !gameSpecific_);
	}

	void Choose(bool gameSpecific) {
		std::shared_ptr<GameInfo> info = g_gameInfoCache->GetInfo(nullptr, gamePath_, GameInfoFlags::PARAM_SFO);
		if (gameSpecific == gameSpecific_ || !info->Ready(GameInfoFlags::PARAM_SFO)) {
			return;
		}
		PlayUISound(UISound::CONFIRM);
		auto di = GetI18NCategory(I18NCat::DIALOG);
		ScreenManager *screenManager = screenManager_;
		if (gameSpecific) {
			const std::string_view question = GetI18NCategory(I18NCat::GAME)->T("Are you sure you want to create a game-specific config?");
			screenManager->push(new MessagePopupScreen(info->GetTitle(), question, di->T("Yes"), di->T("No"), [screenManager, info](bool yes) {
				if (yes) {
					g_Config.CreateGameConfig(info->id);
					g_Config.SaveGameConfig(info->id, info->GetTitle());
					info->hasConfig = true;
					screenManager->RecreateAllViews();
				}
			}));
		} else {
			const std::string_view question = di->T("DeleteConfirmGameConfig", "Do you really want to delete the settings for this game?");
			screenManager->push(new MessagePopupScreen(di->T("Delete"), question, di->T("Delete"), di->T("Cancel"), [screenManager, info](bool yes) {
				if (yes) {
					g_Config.UnloadGameConfig();
					g_Config.DeleteGameConfig(info->id);
					info->hasConfig = false;
					screenManager->RecreateAllViews();
				}
			}));
		}
	}

	ScreenManager *screenManager_;
	Path gamePath_;
	const bool gameSpecific_;  // (looks for a file; the views are made again when it changes)
	std::string labels_[2];
	float middle_ = 0.0f;
	float touchX_ = 0.0f;
	bool touching_ = false;
};

static std::string PageTitle(std::string_view tag) {
	if (startsWith(tag, "RetroAchievements")) {
		return std::string(GetI18NCategory(I18NCat::ACHIEVEMENTS)->T("Achievements"));
	} else if (tag == "Savedata") {
		return std::string(GetI18NCategory(I18NCat::SAVEDATA)->T("Savedata Manager"));
	} else if (tag == "SystemInfo") {
		return std::string(GetI18NCategory(I18NCat::DEVELOPER)->T("System Information"));
	}
	return std::string(GetI18NCategory(I18NCat::DIALOG)->T("Settings"));
}

ViewGroup *TabbedPage(UIScreen *screen, const Path &gamePath, TabHolder *tabs) {
	LinearLayout *page = new LinearLayout(ORIENT_VERTICAL);
	page->SetSpacing(0.0f);

	LinearLayout *header = page->Add(new LinearLayout(ORIENT_HORIZONTAL, PageRow(52.0f, 34.0f)));
	header->SetSpacing(18.0f);
	header->Add(MenuBackButton([screen] {
		// The same as the B button, which can go back a page first.
		screen->key(KeyInput{DEVICE_ID_KEYBOARD, NKCODE_BACK, KeyInputFlags::DOWN});
	}));
	std::string game;
	if (!gamePath.empty()) {
		game = g_gameInfoCache->GetInfo(nullptr, gamePath, GameInfoFlags::PARAM_SFO)->GetTitle();
	}
	header->Add(MenuTitle(PageTitle(screen->tag()), game, new LinearLayoutParams(FILL_PARENT, 52.0f, 1.0f)));
	View *selector = nullptr;
	if (equals(screen->tag(), "GameSettings") && !gamePath.empty() && PSP_GetBootState() == BootState::Complete && PSP_CoreParameter().fileType != IdentifiedFileType::PPSSPP_GE_DUMP) {
		selector = header->Add(new GameConfigSelector(screen->screenManager(), gamePath));
	}

	tabs->ReplaceLayoutParams(new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f, Margins(PAGE_MARGIN, 14, PAGE_MARGIN, 0)));
	page->Add(tabs);
	tabs->EnablePaneNavigation(page, selector);

	auto di = GetI18NCategory(I18NCat::DIALOG);
	page->Add(ButtonHints({{"A", std::string(di->T("Select"))}, {"B", std::string(di->T("Back"))}}))->ReplaceLayoutParams(PageRow(30.0f, 22.0f, 30.0f));
	return page;
}

void StyleTabs(ViewGroup *page, TabHolder *tabs) {
	// The settings' own icons, in the menu's style.
	static constexpr const char *icons[][2] = {
		{"I_SLIDERS", "I_QM_SETTINGS"}, {"I_PSP", "I_QM_SYSTEM"}, {"I_DISPLAY", "I_QM_DISPLAY"}, {"I_SPEAKER_MAX", "I_QM_SOUND"},
		{"I_CONTROLLER", "I_QM_PAD"}, {"I_WIFI", "I_QM_NETWORK"},
	};
	static constexpr uint32_t colors[] = {BLUE, RED, GREEN, ORANGE, VIOLET};
	for (int i = 0; i < (int)tabs->GetTabContentViews().size(); i++) {
		Choice *tab = static_cast<Choice *>(tabs->GetTabView(i));
		const ImageID icon = tab->GetIconLeft();
		for (const auto &[from, to] : icons) {
			if (ImageID(from) == icon) {
				tab->SetIconLeft(ImageID(to));
			}
		}
		tab->SetTileColors(TILE, colors[i % ARRAY_SIZE(colors)]);
		tab->ReplaceLayoutParams(new LinearLayoutParams(FILL_PARENT, 70.0f));
	}
	StylePanel(static_cast<LinearLayout *>(tabs->ContentHolder()));
	page->SetDefaultFocusView(tabs->GetTabView(tabs->GetCurrentTab()));
}

void StylePanel(LinearLayout *panel) {
	panel->SetPadding(Margins(4, 8));
	panel->SetBG(Drawable(TILE));
	panel->View::SetRoundCorners(RoundCorners::All);
	panel->SetRadiusFactor(1.6f);
}

ViewGroup *TwoPanePage(UIScreen *screen, std::string_view title, std::function<void(View *)> menu, LinearLayout **columns) {
	LinearLayout *page = new LinearLayout(ORIENT_VERTICAL);
	page->SetSpacing(0.0f);

	LinearLayout *header = page->Add(new LinearLayout(ORIENT_HORIZONTAL, PageRow(52.0f, 34.0f)));
	header->SetSpacing(18.0f);
	header->Add(MenuBackButton([screen] {
		// The same as the B button, which some screens use themselves.
		screen->key(KeyInput{DEVICE_ID_KEYBOARD, NKCODE_BACK, KeyInputFlags::DOWN});
	}));
	header->Add(MenuTitle(title, "", new LinearLayoutParams(FILL_PARENT, 52.0f, 1.0f)));
	if (menu) {
		Choice *button = header->Add(new Choice(ImageID("I_THREE_DOTS"), new LinearLayoutParams(52.0f, 52.0f)));
		button->SetRoundCorners();
		button->OnClick.Add([menu, button](EventParams &) { menu(button); });
	}

	*columns = page->Add(new LinearLayout(ORIENT_HORIZONTAL, new LinearLayoutParams(FILL_PARENT, FILL_PARENT, 1.0f, Margins(PAGE_MARGIN, 14, PAGE_MARGIN, 0))));
	(*columns)->SetSpacing(18.0f);
	page->SetDefaultFocusView(*columns);

	auto di = GetI18NCategory(I18NCat::DIALOG);
	page->Add(ButtonHints({{"A", std::string(di->T("Select"))}, {"B", std::string(di->T("Back"))}}))->ReplaceLayoutParams(PageRow(30.0f, 22.0f, 30.0f));
	return page;
}

// Keeps text readable on any game.
class ShadeView final : public InertView {
public:
	explicit ShadeView(LayoutParams *layoutParams) : InertView(layoutParams) {}
	void GetContentDimensions(const UIContext &, float &w, float &h) const override { w = h = 0.0f; }
	std::string DescribeText() const override { return ""; }
	void Draw(UIContext &dc) override {
		dc.Flush();
		dc.BeginNoTex();
		dc.Draw()->RectVGradient(bounds_.x, bounds_.y, bounds_.x2(), bounds_.y + 130.0f, Color(6, 11, 21, 220), Color(6, 11, 21, 0));
		dc.Draw()->RectVGradient(bounds_.x, bounds_.y2() - 100.0f, bounds_.x2(), bounds_.y2(), Color(6, 11, 21, 0), Color(6, 11, 21, 220));
		dc.Flush();
		dc.Begin();
	}
};

OverlayPage CreateOverlayPage(UIScreen *screen, ViewGroup *root, std::string_view title) {
	OverlayPage page{};
	root->Add(new ShadeView(new AnchorLayoutParams(FILL_PARENT, FILL_PARENT, 0.0f, 0.0f, 0.0f, 0.0f)));

	page.header = root->Add(new LinearLayout(ORIENT_HORIZONTAL, new AnchorLayoutParams(FILL_PARENT, 52.0f, PAGE_MARGIN, 34.0f, PAGE_MARGIN, NONE)));
	page.header->SetSpacing(18.0f);
	page.back = page.header->Add(MenuBackButton([screen] { screen->TriggerFinish(DR_BACK); }));
	page.header->Add(MenuTitle(title, "", new LinearLayoutParams(FILL_PARENT, 52.0f, 1.0f)));

	ScrollView *scroll = root->Add(new ScrollView(ORIENT_VERTICAL, new AnchorLayoutParams(520.0f, FILL_PARENT, PAGE_MARGIN, 100.0f, NONE, 82.0f)));
	scroll->SetClickableBackground(true);
	page.list = scroll->Add(new ChoiceGroupList());
	page.list->SetBG(Drawable(TILE));
	page.list->SetRoundCorners();
	page.list->SetRadiusFactor(1.6f);
	root->SetDefaultFocusView(page.list);
	root->SetFocusNavigation([list = page.list](View *origin, FocusMove direction) -> View * {
		if (!list->ContainsSubview(origin) || (direction != FocusMove::UP && direction != FocusMove::DOWN)) {
			return nullptr;
		}
		View *next = origin;
		do {
			next = list->FindNeighbor(next, direction, NeighborResult()).view;
		} while (next && !next->IsEnabled());
		// What's beside the list is to the right, or up from its top.
		return next || direction == FocusMove::UP ? next : origin;
	});

	auto di = GetI18NCategory(I18NCat::DIALOG);
	root->Add(ButtonHints({{"A", std::string(di->T("Select"))}, {"B", std::string(di->T("Back"))}}))->ReplaceLayoutParams(new AnchorLayoutParams(FILL_PARENT, 30.0f, PAGE_MARGIN, NONE, PAGE_MARGIN, 30.0f));
	return page;
}

} // namespace SwitchUI
