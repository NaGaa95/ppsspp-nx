#pragma once

#include <cstdint>
#include <vector>

// RGBA pictures for the launcher and the HOME Menu.
namespace SwitchPicture {

// In a smaller size: every pixel is the average of those it covers.
std::vector<uint8_t> Shrink(const uint8_t *pixels, int width, int height, int newWidth, int newHeight);

// 256x256 pixels in RGB: the whole picture, on its own blurred colors where it leaves room. Empty when nothing of it is visible.
std::vector<uint8_t> HomeMenuIcon(const uint8_t *pixels, int width, int height);

}  // namespace SwitchPicture
