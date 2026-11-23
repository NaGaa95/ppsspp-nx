// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

// GameShare (Switch 2): another Nintendo Switch or Switch 2 console joins a local GameShare session
// (Common/nx2_gameshare) and plays the PSP game with this console. On Vulkan and Drako3D it gets a
// screen of its own with a copy of this console's picture and sound; on OpenGL it mirrors this
// console. Its controller is a second gamepad that drives the same PSP controls, or the only one
// when the swap option (Shared / Guest only) gives it the controls alone. On the Switch these do
// nothing.

namespace Draw {
class DrawContext;
}

namespace SwitchGameShare {

// The launcher asked for the game to run with GameShare
void Configure(bool requested);
// Once per frame on the render thread: starts the session the launcher asked for (the matchmaking
// applet runs, the game waits), follows the guest's connection and feeds its controller. False once
// matchmaking was cancelled: the app goes back to the launcher.
bool Frame(Draw::DrawContext *draw);
bool Active();
// The guest drives the PSP alone; this console's controllers keep the menus
bool GuestOnly();
void SetGuestOnly(bool guestOnly);
// Before the graphics shut down
void End(Draw::DrawContext *draw);

}  // namespace SwitchGameShare
