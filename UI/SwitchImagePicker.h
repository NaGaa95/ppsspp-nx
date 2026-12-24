#pragma once

#include <functional>

#include "Common/File/Path.h"

class UIScreen;

// Chooses a PNG or JPEG file, from the folder it starts in.
UIScreen *CreateSwitchImagePickerScreen(const Path &start, std::function<void(const Path &)> selected);
