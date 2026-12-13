// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

// Waits for the detached threads that still run. None may be left when the homebrew loader takes the process back.
void SwitchThreads_JoinDetached();
