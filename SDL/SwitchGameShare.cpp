// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#include "SDL/SwitchGameShare.h"

#if defined(__SWITCH2__)

#include <cmath>
#include <string>

#include "Common/CommonTypes.h"
#include "Common/GPU/Deko3D/DekoContext.h"
#include "Common/GPU/Vulkan/VulkanRenderManager.h"
#include "Common/GPU/thin3d.h"
#include "Common/Input/InputState.h"
#include "Common/Log.h"
#include "Common/System/NativeApp.h"
#include "Common/System/OSD.h"
#include "Common/nx2_gameshare.h"
#include "Core/Config.h"
#include "Core/ConfigValues.h"
#include "Core/ControlMapper.h"
#include "Core/KeyMap.h"

namespace SwitchGameShare {
namespace {

// The guest's controller: PPSSPP's second gamepad, mapped like the first
constexpr InputDeviceID GUEST_DEVICE = DEVICE_ID_PAD_1;

bool s_requested = false;
bool s_mapped = false;
Draw::DrawContext *s_draw = nullptr;
VKRSwapchain *s_mirror = nullptr;
uint64_t s_guestButtons = 0;
float s_guestAxes[6]{};

// The SDL frontend's names for the Switch's buttons (SDLJoystick), so the first gamepad's mappings fit
struct GuestButton {
	uint64_t mask;
	InputKeyCode key;
};
const GuestButton GUEST_BUTTONS[] = {
	{HidNpadButton_B, NKCODE_BUTTON_2},		 {HidNpadButton_A, NKCODE_BUTTON_3},
	{HidNpadButton_Y, NKCODE_BUTTON_4},		 {HidNpadButton_X, NKCODE_BUTTON_1},
	{HidNpadButton_R, NKCODE_BUTTON_5},		 {HidNpadButton_L, NKCODE_BUTTON_6},
	{HidNpadButton_Plus, NKCODE_BUTTON_10},	 {HidNpadButton_Minus, NKCODE_BUTTON_9},
	{HidNpadButton_Up, NKCODE_DPAD_UP},		 {HidNpadButton_Down, NKCODE_DPAD_DOWN},
	{HidNpadButton_Left, NKCODE_DPAD_LEFT},	 {HidNpadButton_Right, NKCODE_DPAD_RIGHT},
	{HidNpadButton_StickL, NKCODE_BUTTON_THUMBL}, {HidNpadButton_StickR, NKCODE_BUTTON_THUMBR},
};
const InputAxis GUEST_AXES[6] = {JOYSTICK_AXIS_X, JOYSTICK_AXIS_Y, JOYSTICK_AXIS_Z, JOYSTICK_AXIS_RZ,
								 JOYSTICK_AXIS_LTRIGGER, JOYSTICK_AXIS_RTRIGGER};

bool SeparateScreen() {
	return g_Config.iGPUBackend == (int)GPUBackend::VULKAN || g_Config.iGPUBackend == (int)GPUBackend::DEKO3D;
}

// The renderer's screen on the guest's window (made on the render thread, before matchmaking)
bool OpenScreen(void *window, int width, int height, void *) {
	if (!s_draw) {
		return false;
	}
	if (g_Config.iGPUBackend == (int)GPUBackend::DEKO3D) {
		return Draw::Deko3DOpenGuestScreen(s_draw, window);
	}
	auto *renderManager = (VulkanRenderManager *)s_draw->GetNativeObject(Draw::NativeObject::RENDER_MANAGER);
	std::string error;
	s_mirror = renderManager ? renderManager->CreateExtraSwapchain(WINDOWSYSTEM_SWITCH, window, nullptr, width, height, &error) : nullptr;
	if (!s_mirror) {
		ERROR_LOG(Log::G3D, "GameShare: no Vulkan swapchain on the guest's display: %s", error.c_str());
		return false;
	}
	renderManager->SetMirrorSwapchain(s_mirror);
	return true;
}

void CloseScreen(void *) {
	if (!s_draw) {
		return;
	}
	if (g_Config.iGPUBackend == (int)GPUBackend::DEKO3D) {
		Draw::Deko3DCloseGuestScreen(s_draw);
	} else if (s_mirror) {
		auto *renderManager = (VulkanRenderManager *)s_draw->GetNativeObject(Draw::NativeObject::RENDER_MANAGER);
		renderManager->SetMirrorSwapchain(nullptr);
		renderManager->DestroyExtraSwapchain(s_mirror);
	}
	s_mirror = nullptr;
}

void ReleaseGuestInput() {
	for (const GuestButton &button : GUEST_BUTTONS) {
		if (s_guestButtons & button.mask) {
			KeyInput key{GUEST_DEVICE, button.key, KeyInputFlags::UP};
			NativeKey(key);
		}
	}
	s_guestButtons = 0;
	for (int i = 0; i < 6; ++i) {
		if (s_guestAxes[i] != 0.0f) {
			AxisInput axis{GUEST_DEVICE, GUEST_AXES[i], 0.0f};
			NativeAxis(&axis, 1);
			s_guestAxes[i] = 0.0f;
		}
	}
}

// The guest's buttons and sticks as the second gamepad's key and axis events (the menus get them too)
void PollGuestInput() {
	Nx2GameShareInput input{};
	if (!nx2GameShareGetGuestInput(&input)) {
		ReleaseGuestInput();
		return;
	}
	for (const GuestButton &button : GUEST_BUTTONS) {
		const bool down = (input.buttons & button.mask) != 0;
		if (down != ((s_guestButtons & button.mask) != 0)) {
			KeyInput key{GUEST_DEVICE, button.key, down ? KeyInputFlags::DOWN : KeyInputFlags::UP};
			NativeKey(key);
		}
	}
	s_guestButtons = input.buttons;
	// (SDL's sticks point down for positive Y)
	const float values[6] = {
		input.stick[0] / 32767.0f, -input.stick[1] / 32767.0f, input.stick[2] / 32767.0f, -input.stick[3] / 32767.0f,
		(input.buttons & HidNpadButton_ZL) ? 1.0f : 0.0f, (input.buttons & HidNpadButton_ZR) ? 1.0f : 0.0f,
	};
	for (int i = 0; i < 6; ++i) {
		const float value = std::fmax(-1.0f, std::fmin(1.0f, values[i]));
		if (value != s_guestAxes[i]) {
			AxisInput axis{GUEST_DEVICE, GUEST_AXES[i], value};
			NativeAxis(&axis, 1);
			s_guestAxes[i] = value;
		}
	}
}

void ApplyGuestOnly() {
	g_controlMapper.SetBlockedGameDevice(GuestOnly() && Active() ? (int)DEVICE_ID_PAD_0 : -2);
}

}  // namespace

void Configure(bool requested) {
	s_requested = requested;
	nx2GameShareConfigure(requested, g_Config.iSwitchGameSharePlayer == 1);
}

bool Active() {
	return nx2GameShareActive();
}

bool GuestOnly() {
	return nx2GameShareSwapRoles();
}

void SetGuestOnly(bool guestOnly) {
	nx2GameShareSetSwapRoles(guestOnly);
	ApplyGuestOnly();
}

bool Frame(Draw::DrawContext *draw) {
	if (s_requested && !nx2GameShareActive()) {
		s_requested = false;
		s_draw = draw;
		static const Nx2GameShareScreen screen = {OpenScreen, CloseScreen, nullptr};
		char error[256]{};
		switch (nx2GameShareBegin(SeparateScreen() ? &screen : nullptr, error, sizeof(error))) {
		case Nx2GameShare_Started:
			// The guest's gamepad drives the PSP controls the first one does
			KeyMap::CopyDeviceMappings(DEVICE_ID_PAD_0, GUEST_DEVICE);
			s_mapped = true;
			ApplyGuestOnly();
			INFO_LOG(Log::System, "GameShare: started (%s)", SeparateScreen() ? "guest screen" : "mirrored");
			break;
		case Nx2GameShare_Cancelled:
			INFO_LOG(Log::System, "GameShare: matchmaking cancelled");
			return false;
		default:
			// (the game runs without it)
			ERROR_LOG(Log::System, "GameShare: %s", error);
			g_OSD.Show(OSDType::MESSAGE_ERROR, std::string("GameShare could not start: ") + error, 10.0f);
			break;
		}
	}
	if (!nx2GameShareActive()) {
		return true;
	}
	nx2GameShareUpdate();
	PollGuestInput();
	return true;
}

void End(Draw::DrawContext *draw) {
	if (!nx2GameShareActive() && !s_mapped) {
		return;
	}
	s_draw = draw;
	ReleaseGuestInput();
	if (s_mapped) {
		KeyMap::RemoveDeviceMappings(GUEST_DEVICE);
		s_mapped = false;
	}
	g_controlMapper.SetBlockedGameDevice(-2);
	nx2GameShareEnd();
	s_draw = nullptr;
}

}  // namespace SwitchGameShare

#else

namespace SwitchGameShare {

void Configure(bool) {}
bool Frame(Draw::DrawContext *) {
	return true;
}
bool Active() {
	return false;
}
bool GuestOnly() {
	return false;
}
void SetGuestOnly(bool) {}
void End(Draw::DrawContext *) {}

}  // namespace SwitchGameShare

#endif
