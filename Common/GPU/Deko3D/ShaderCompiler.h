// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

#pragma once

#include <string>
#include "Common/GPU/Shader.h"

// Produces a self-contained DKSH program. The binding masks are used by the native descriptor cache.
// Sampled-image bindings are rebased separately from UBO/SSBO/image bindings.
// clipDistances and cullDistances, if given, get how many of each the compiled shader writes.
bool CompileDeko3DShader(ShaderStage stage, const char *source, std::string *binary, uint32_t *arrayTextures, uint32_t *textures,
						 std::string *error, uint32_t textureBindingBase = 0, uint32_t *clipDistances = nullptr,
						 uint32_t *cullDistances = nullptr);

// How many clip and cull distances GLSL source writes: the highest index used plus one, or a redeclared size.
void Deko3DCountDistances(const char *source, uint32_t *clipDistances, uint32_t *cullDistances);
