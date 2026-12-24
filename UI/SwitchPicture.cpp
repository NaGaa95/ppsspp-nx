#include "UI/SwitchPicture.h"

#include <algorithm>
#include <cstdlib>

namespace SwitchPicture {

std::vector<uint8_t> Shrink(const uint8_t *pixels, int width, int height, int newWidth, int newHeight) {
	std::vector<uint8_t> result((size_t)newWidth * newHeight * 4);
	// Colors are weighted by their alpha
	std::vector<float> line((size_t)newWidth * 4), sum(line.size());
	const float scaleX = (float)newWidth / width, scaleY = (float)newHeight / height;
	int row = 0;
	const auto finishRow = [&] {
		uint8_t *out = &result[(size_t)row * newWidth * 4];
		for (const float *pixel = sum.data(); pixel != sum.data() + sum.size(); pixel += 4, out += 4) {
			for (int c = 0; c < 3; ++c)
				out[c] = pixel[3] > 0.f ? (uint8_t)std::min(255.f, pixel[c] / pixel[3] + .5f) : 0;
			out[3] = (uint8_t)std::min(255.f, pixel[3] + .5f);
		}
		std::fill(sum.begin(), sum.end(), 0.f);
		++row;
	};
	const auto addLine = [&](float weight) {
		for (size_t i = 0; i < line.size(); ++i)
			sum[i] += line[i] * weight;
	};
	for (int y = 0; y < height; ++y) {
		std::fill(line.begin(), line.end(), 0.f);
		const uint8_t *in = pixels + (size_t)y * width * 4;
		const auto addPixel = [&](int x, float weight) {
			float *out = &line[(size_t)x * 4];
			weight *= in[3];
			for (int c = 0; c < 3; ++c)
				out[c] += in[c] * weight;
			out[3] += weight;
		};
		for (int x = 0; x < width; ++x, in += 4) {
			const float left = x * scaleX, right = left + scaleX;
			const int first = std::min((int)left, newWidth - 1);
			addPixel(first, std::min(right, first + 1.f) - left);
			if (right > first + 1 && first + 1 < newWidth)
				addPixel(first + 1, right - (first + 1));
		}
		const float top = y * scaleY, bottom = top + scaleY;
		addLine(std::min(bottom, row + 1.f) - top);
		if (bottom >= row + 1 && row + 1 < newHeight) {
			finishRow();
			addLine(bottom - row);
		}
	}
	finishRow();
	return result;
}

std::vector<uint8_t> HomeMenuIcon(const uint8_t *pixels, int width, int height) {
	constexpr int side = 256, GRID = 6;
	const auto add = [&](int x, int y, double(&sum)[4]) {
		const uint8_t *pixel = pixels + ((size_t)y * width + x) * 4;
		for (int c = 0; c < 3; ++c)
			sum[c] += pixel[c] * pixel[3];
		sum[3] += pixel[3];
	};

	// The picture's colors on a coarse grid, without its transparent pixels
	double cells[GRID][GRID][4]{}, all[4]{};
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x)
			add(x, y, cells[y * GRID / height][x * GRID / width]);
	}
	for (const auto &row : cells) {
		for (const auto &cell : row) {
			for (int c = 0; c < 4; ++c)
				all[c] += cell[c];
		}
	}
	if (all[3] <= 0)
		return {};
	const double weight = all[3] / (GRID * GRID) * .25;
	for (auto &row : cells) {
		for (auto &cell : row) {
			for (int c = 0; c < 3; ++c)
				cell[c] = (cell[c] + all[c] / all[3] * weight) / (cell[3] + weight);
		}
	}

	const int longer = std::max(width, height);
	const bool square = std::abs(width - height) * 25 <= longer;
	const int shownWidth = square ? side : std::max(1, width * side / longer), shownHeight = square ? side : std::max(1, height * side / longer);
	const int left = (side - shownWidth) / 2, top = (side - shownHeight) / 2;
	std::vector<uint8_t> icon((size_t)side * side * 3);
	uint8_t *out = icon.data();
	for (int y = 0; y < side; ++y) {
		const double v = std::clamp((y + .5) * GRID / side - .5, 0., GRID - 1.);
		const int row = std::min((int)v, GRID - 2);
		for (int x = 0; x < side; ++x, out += 3) {
			const double u = std::clamp((x + .5) * GRID / side - .5, 0., GRID - 1.);
			const int column = std::min((int)u, GRID - 2);
			double picture[4]{}, count = 0;
			const int px = x - left, py = y - top;
			if (px >= 0 && px < shownWidth && py >= 0 && py < shownHeight) {
				// The pixels it covers, or in a small picture the four around it
				const double fx = std::clamp((px + .5) * width / shownWidth - .5, 0., width - 1.), fy = std::clamp((py + .5) * height / shownHeight - .5, 0., height - 1.);
				if (width >= shownWidth) {
					const int x0 = px * width / shownWidth, x1 = std::max(x0 + 1, (px + 1) * width / shownWidth);
					const int y0 = py * height / shownHeight, y1 = std::max(y0 + 1, (py + 1) * height / shownHeight);
					for (int sy = y0; sy < y1; ++sy) {
						for (int sx = x0; sx < x1; ++sx)
							add(sx, sy, picture);
					}
					count = (double)(x1 - x0) * (y1 - y0) * 255;
				} else {
					const int x0 = (int)fx, y0 = (int)fy;
					for (int corner = 0; corner < 4; ++corner) {
						double near[4]{};
						add(std::min(x0 + corner % 2, width - 1), std::min(y0 + corner / 2, height - 1), near);
						const double share = (corner % 2 ? fx - x0 : 1 - fx + x0) * (corner / 2 ? fy - y0 : 1 - fy + y0);
						for (int c = 0; c < 4; ++c)
							picture[c] += near[c] * share;
					}
					count = 255;
				}
			}
			for (int c = 0; c < 3; ++c) {
				const double upper = cells[row][column][c] + (cells[row][column + 1][c] - cells[row][column][c]) * (u - column);
				const double lower = cells[row + 1][column][c] + (cells[row + 1][column + 1][c] - cells[row + 1][column][c]) * (u - column);
				double value = (upper + (lower - upper) * (v - row)) * .8;
				if (count > 0)
					value = picture[c] / count + value * (1 - picture[3] / count);
				out[c] = (uint8_t)std::clamp(value + .5, 0., 255.);
			}
		}
	}
	return icon;
}

}  // namespace SwitchPicture
