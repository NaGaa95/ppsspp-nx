/*
 * Embedded GLSL 450 fragment shaders for open MAKO Spatial Scaler and SMAA 1x (HIGH).
 *
 * - MAKO Spatial Scaler: SPDX-License-Identifier: GPL-3.0-or-later
 *   Ported from MAKO's engine/mako-render/src/shaders/spatial_scaling.comp
 *   (9-tap folded sharpened cubic kernel, tension 0.8, contrast-aware anti-ringing,
 *   3.0x baseline bounded local sharpening).
 * - MAKO SMAA 1x (HIGH): SPDX-License-Identifier: MIT
 *   Ported from https://github.com/iryoku/smaa (commit 71c806a8) via MAKO's smaa.comp.
 *   Copyright (C) 2013 Jorge Jimenez, Jose I. Echevarria, Belen Masia,
 *   Fernando Navarro, Diego Gutierrez.
 */
#pragma once

namespace MakoPost {

inline constexpr const char *kQuadVertexShader = R"(#version 450
layout(location = 0) in vec3 a_position;
layout(location = 0) out vec2 v_uv;

void main() {
    v_uv = a_position.xy * 0.5 + 0.5;
    gl_Position = vec4(a_position.xy, 0.0, 1.0);
}
)";

inline constexpr const char *kScaleFragmentShader = R"(#version 450
layout(std140, set = 0, binding = 0) uniform MakoScaleUB {
    ivec2 srcOffset;
    ivec2 srcSize;
    ivec2 dstSize;
    float sharpness;
    float pad0;
} pc;

layout(set = 0, binding = 1) uniform sampler2D imgSrc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

float makoLuma(vec3 color) {
    return dot(color, vec3(0.2126, 0.7152, 0.0722));
}

vec4 sharpenedCubicWeights(float fraction) {
    float f2 = fraction * fraction;
    float f3 = f2 * fraction;
    // Upstream MAKO spatial_scaling.comp uses tension 0.8 (crisper than Catmull-Rom 0.5)
    // paired with local min/max clamping and contrast-aware anti-ringing.
    const float reconstructionTension = 0.8;
    return vec4(
        reconstructionTension * (-fraction + 2.0 * f2 - f3),
        1.0 + (reconstructionTension - 3.0) * f2 + (2.0 - reconstructionTension) * f3,
        reconstructionTension * fraction + (3.0 - 2.0 * reconstructionTension) * f2 + (reconstructionTension - 2.0) * f3,
        reconstructionTension * (-f2 + f3)
    );
}

void main() {
    ivec2 dstCoord = clamp(ivec2(floor(v_uv * vec2(pc.dstSize))), ivec2(0), pc.dstSize - ivec2(1));

    vec2 texSize = vec2(textureSize(imgSrc, 0));
    vec2 srcMin = vec2(pc.srcOffset);
    vec2 srcMax = vec2(pc.srcOffset + pc.srcSize - ivec2(1));
    vec2 uvMin = (srcMin + vec2(0.5)) / texSize;
    vec2 uvMax = (srcMax + vec2(0.5)) / texSize;

    vec2 dstSizeF = max(vec2(pc.dstSize), vec2(1.0));
    vec2 srcSizeF = max(vec2(pc.srcSize), vec2(1.0));
    vec2 srcPos = srcMin + ((vec2(dstCoord) + vec2(0.5)) * (srcSizeF / dstSizeF)) - vec2(0.5);
    vec2 base = floor(srcPos);
    vec2 frac = clamp(srcPos - base, vec2(0.0), vec2(1.0));

    vec4 wx = sharpenedCubicWeights(frac.x);
    vec4 wy = sharpenedCubicWeights(frac.y);

    // Fold the 4x4 cubic footprint into 9 bilinear samples (3x3).
    float xWeight[3];
    float xCoord[3];
    xWeight[0] = wx.x;
    xCoord[0] = base.x - 1.0;
    float xCenterWeight = wx.y + wx.z;
    xWeight[1] = xCenterWeight;
    xCoord[1] = base.x + (abs(xCenterWeight) > 1e-6 ? (wx.z / xCenterWeight) : 0.5);
    xWeight[2] = wx.w;
    xCoord[2] = base.x + 2.0;

    float yWeight[3];
    float yCoord[3];
    yWeight[0] = wy.x;
    yCoord[0] = base.y - 1.0;
    float yCenterWeight = wy.y + wy.z;
    yWeight[1] = yCenterWeight;
    yCoord[1] = base.y + (abs(yCenterWeight) > 1e-6 ? (wy.z / yCenterWeight) : 0.5);
    yWeight[2] = wy.w;
    yCoord[2] = base.y + 2.0;

    vec4 reconstructed = vec4(0.0);
    for (int j = 0; j < 3; ++j) {
        vec4 row = vec4(0.0);
        for (int i = 0; i < 3; ++i) {
            vec2 uv = clamp((vec2(xCoord[i], yCoord[j]) + vec2(0.5)) / texSize, uvMin, uvMax);
            row += textureLod(imgSrc, uv, 0.0) * xWeight[i];
        }
        reconstructed += row * yWeight[j];
    }

    ivec2 c00 = clamp(ivec2(base), pc.srcOffset, pc.srcOffset + pc.srcSize - ivec2(1));
    ivec2 c10 = clamp(ivec2(base) + ivec2(1, 0), pc.srcOffset, pc.srcOffset + pc.srcSize - ivec2(1));
    ivec2 c01 = clamp(ivec2(base) + ivec2(0, 1), pc.srcOffset, pc.srcOffset + pc.srcSize - ivec2(1));
    ivec2 c11 = clamp(ivec2(base) + ivec2(1, 1), pc.srcOffset, pc.srcOffset + pc.srcSize - ivec2(1));

    vec4 center00 = texelFetch(imgSrc, c00, 0);
    vec4 center10 = texelFetch(imgSrc, c10, 0);
    vec4 center01 = texelFetch(imgSrc, c01, 0);
    vec4 center11 = texelFetch(imgSrc, c11, 0);

    vec4 bilinear = mix(mix(center00, center10, frac.x), mix(center01, center11, frac.x), frac.y);
    vec4 localMinimum = min(min(center00, center10), min(center01, center11));
    vec4 localMaximum = max(max(center00, center10), max(center01, center11));
    reconstructed = clamp(reconstructed, localMinimum, localMaximum);

    float l00 = makoLuma(center00.rgb);
    float l10 = makoLuma(center10.rgb);
    float l01 = makoLuma(center01.rgb);
    float l11 = makoLuma(center11.rgb);
    float minimumLuma = min(min(l00, l10), min(l01, l11));
    float maximumLuma = max(max(l00, l10), max(l01, l11));
    float contrast = maximumLuma - minimumLuma;
    float ringingRisk = smoothstep(0.06, 0.30, contrast);
    vec3 baseColor = mix(reconstructed.rgb, bilinear.rgb, ringingRisk * 0.22);

    vec3 localAverage = 0.25 * (center00.rgb + center10.rgb + center01.rgb + center11.rgb);
    float horizontalEdge = abs(l10 - l00) + abs(l11 - l01);
    float verticalEdge = abs(l01 - l00) + abs(l11 - l10);
    float edgeDirectionConfidence = abs(horizontalEdge - verticalEdge) /
        (horizontalEdge + verticalEdge + 0.0001);

    const float sharpeningBaseline = 3.0;
    float sharp = clamp(pc.sharpness, 0.0, 1.0);
    float sharpeningGain = sharpeningBaseline * sharp *
        mix(0.18, 0.32, edgeDirectionConfidence) *
        mix(1.0, 0.55, ringingRisk);
    vec3 sharpened = baseColor + (baseColor - localAverage) * sharpeningGain;

    vec3 envelope = vec3(sharpeningBaseline * (0.02 + contrast * 0.08));
    sharpened = clamp(sharpened, localMinimum.rgb - envelope, localMaximum.rgb + envelope);

    fragColor = vec4(clamp(sharpened, vec3(0.0), vec3(1.0)), clamp(reconstructed.a, 0.0, 1.0));
}
)";

inline constexpr const char *kSmaaEdgesFragmentShader = R"(#version 450
#define SMAA_THRESHOLD 0.1
#define SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR 2.0

layout(std140, set = 0, binding = 0) uniform MakoSmaaUB {
    vec4 pad0;
};
layout(set = 0, binding = 1) uniform sampler2D colorTex;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

void main() {
    ivec2 size = textureSize(colorTex, 0);
    ivec2 maxCoord = size - ivec2(1);
    ivec2 position = clamp(ivec2(floor(v_uv * vec2(size))), ivec2(0), maxCoord);

    vec3 weights = vec3(0.2126, 0.7152, 0.0722);
    float L = dot(texelFetch(colorTex, position, 0).rgb, weights);
    float Lleft = dot(texelFetch(colorTex, clamp(position + ivec2(-1, 0), ivec2(0), maxCoord), 0).rgb, weights);
    float Ltop = dot(texelFetch(colorTex, clamp(position + ivec2(0, -1), ivec2(0), maxCoord), 0).rgb, weights);

    vec4 delta;
    delta.xy = abs(L - vec2(Lleft, Ltop));
    vec2 edges = step(vec2(SMAA_THRESHOLD), delta.xy);

    if (dot(edges, vec2(1.0)) == 0.0) {
        fragColor = vec4(0.0);
        return;
    }

    float Lright = dot(texelFetch(colorTex, clamp(position + ivec2(1, 0), ivec2(0), maxCoord), 0).rgb, weights);
    float Lbottom = dot(texelFetch(colorTex, clamp(position + ivec2(0, 1), ivec2(0), maxCoord), 0).rgb, weights);
    delta.zw = abs(L - vec2(Lright, Lbottom));

    vec2 maxDelta = max(delta.xy, delta.zw);

    float Lleftleft = dot(texelFetch(colorTex, clamp(position + ivec2(-2, 0), ivec2(0), maxCoord), 0).rgb, weights);
    float Ltoptop = dot(texelFetch(colorTex, clamp(position + ivec2(0, -2), ivec2(0), maxCoord), 0).rgb, weights);
    delta.zw = abs(vec2(Lleft, Ltop) - vec2(Lleftleft, Ltoptop));

    maxDelta = max(maxDelta.xy, delta.zw);
    float finalDelta = max(maxDelta.x, maxDelta.y);

    edges.xy *= step(finalDelta, SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR * delta.xy);
    fragColor = vec4(edges, 0.0, 1.0);
}
)";

inline constexpr const char *kSmaaWeightsFragmentShader = R"(#version 450
#define SMAA_MAX_SEARCH_STEPS 16
#define SMAA_MAX_SEARCH_STEPS_DIAG 8
#define SMAA_CORNER_ROUNDING 25
#define SMAA_AREATEX_MAX_DISTANCE 16
#define SMAA_AREATEX_MAX_DISTANCE_DIAG 20
#define SMAA_AREATEX_PIXEL_SIZE (1.0 / vec2(160.0, 80.0))
#define SMAA_SEARCHTEX_SIZE vec2(66.0, 33.0)
#define SMAA_SEARCHTEX_PACKED_SIZE vec2(64.0, 16.0)
#define SMAA_CORNER_ROUNDING_NORM (float(SMAA_CORNER_ROUNDING) / 100.0)

layout(std140, set = 0, binding = 0) uniform MakoSmaaUB {
    vec4 pad0;
};
layout(set = 0, binding = 1) uniform sampler2D edgesTex;
layout(set = 0, binding = 2) uniform sampler2D areaTex;
layout(set = 0, binding = 3) uniform sampler2D searchTex;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

vec4 metrics = vec4(0.0);

void movc(bvec2 cond, inout vec2 variable, vec2 value) {
    if (cond.x) variable.x = value.x;
    if (cond.y) variable.y = value.y;
}

vec2 decodeDiagBilinearAccess(vec2 e) {
    e.r = e.r * abs(5.0 * e.r - 5.0 * 0.75);
    return roundEven(e);
}

vec4 decodeDiagBilinearAccess(vec4 e) {
    e.rb = e.rb * abs(5.0 * e.rb - 5.0 * 0.75);
    return roundEven(e);
}

vec2 searchDiag1(vec2 texcoord, vec2 direction, out vec2 e) {
    vec4 coord = vec4(texcoord, -1.0, 1.0);
    vec3 t = vec3(metrics.xy, 1.0);
    e = vec2(0.0);
    while (coord.z < float(SMAA_MAX_SEARCH_STEPS_DIAG - 1) && coord.w > 0.9) {
        coord.xyz = t * vec3(direction, 1.0) + coord.xyz;
        e = textureLod(edgesTex, coord.xy, 0.0).rg;
        coord.w = dot(e, vec2(0.5));
    }
    return coord.zw;
}

vec2 searchDiag2(vec2 texcoord, vec2 direction, out vec2 e) {
    vec4 coord = vec4(texcoord, -1.0, 1.0);
    coord.x += 0.25 * metrics.x;
    vec3 t = vec3(metrics.xy, 1.0);
    e = vec2(0.0);
    while (coord.z < float(SMAA_MAX_SEARCH_STEPS_DIAG - 1) && coord.w > 0.9) {
        coord.xyz = t * vec3(direction, 1.0) + coord.xyz;
        e = textureLod(edgesTex, coord.xy, 0.0).rg;
        e = decodeDiagBilinearAccess(e);
        coord.w = dot(e, vec2(0.5));
    }
    return coord.zw;
}

vec2 areaDiag(vec2 dist, vec2 e) {
    vec2 texcoord = vec2(SMAA_AREATEX_MAX_DISTANCE_DIAG) * e + dist;
    texcoord = SMAA_AREATEX_PIXEL_SIZE * texcoord + 0.5 * SMAA_AREATEX_PIXEL_SIZE;
    texcoord.x += 0.5;
    return textureLod(areaTex, texcoord, 0.0).rg;
}

vec2 calculateDiagWeights(vec2 texcoord, vec2 e) {
    vec2 weights = vec2(0.0);
    vec4 d;
    vec2 end;
    if (e.r > 0.0) {
        d.xz = searchDiag1(texcoord, vec2(-1.0, 1.0), end);
        d.x += float(end.y > 0.9);
    } else {
        d.xz = vec2(0.0);
    }
    d.yw = searchDiag1(texcoord, vec2(1.0, -1.0), end);

    if (d.x + d.y > 2.0) {
        vec4 coords = vec4(-d.x + 0.25, d.x, d.y, -d.y - 0.25) * metrics.xyxy + texcoord.xyxy;
        vec4 c;
        c.xy = textureLodOffset(edgesTex, coords.xy, 0.0, ivec2(-1, 0)).rg;
        c.zw = textureLodOffset(edgesTex, coords.zw, 0.0, ivec2(1, 0)).rg;
        c.yxwz = decodeDiagBilinearAccess(c.xyzw);
        vec2 cc = vec2(2.0) * c.xz + c.yw;
        movc(bvec2(step(0.9, d.zw)), cc, vec2(0.0));
        weights += areaDiag(d.xy, cc);
    }

    d.xz = searchDiag2(texcoord, vec2(-1.0, -1.0), end);
    if (textureLodOffset(edgesTex, texcoord, 0.0, ivec2(1, 0)).r > 0.0) {
        d.yw = searchDiag2(texcoord, vec2(1.0, 1.0), end);
        d.y += float(end.y > 0.9);
    } else {
        d.yw = vec2(0.0);
    }

    if (d.x + d.y > 2.0) {
        vec4 coords = vec4(-d.x, -d.x, d.y, d.y) * metrics.xyxy + texcoord.xyxy;
        vec4 c;
        c.x = textureLodOffset(edgesTex, coords.xy, 0.0, ivec2(-1, 0)).g;
        c.y = textureLodOffset(edgesTex, coords.xy, 0.0, ivec2(0, -1)).r;
        c.zw = textureLodOffset(edgesTex, coords.zw, 0.0, ivec2(1, 0)).gr;
        vec2 cc = vec2(2.0) * c.xz + c.yw;
        movc(bvec2(step(0.9, d.zw)), cc, vec2(0.0));
        weights += areaDiag(d.xy, cc).gr;
    }
    return weights;
}

float searchLength(vec2 e, float offset) {
    vec2 scale = SMAA_SEARCHTEX_SIZE * vec2(0.5, -1.0);
    vec2 bias = SMAA_SEARCHTEX_SIZE * vec2(offset, 1.0);
    scale += vec2(-1.0, 1.0);
    bias += vec2(0.5, -0.5);
    scale *= 1.0 / SMAA_SEARCHTEX_PACKED_SIZE;
    bias *= 1.0 / SMAA_SEARCHTEX_PACKED_SIZE;
    return textureLod(searchTex, scale * e + bias, 0.0).r;
}

float searchXLeft(vec2 texcoord, float end) {
    vec2 e = vec2(0.0, 1.0);
    while (texcoord.x > end && e.g > 0.8281 && e.r == 0.0) {
        e = textureLod(edgesTex, texcoord, 0.0).rg;
        texcoord = -vec2(2.0, 0.0) * metrics.xy + texcoord;
    }
    float offset = -(255.0 / 127.0) * searchLength(e, 0.0) + 3.25;
    return metrics.x * offset + texcoord.x;
}

float searchXRight(vec2 texcoord, float end) {
    vec2 e = vec2(0.0, 1.0);
    while (texcoord.x < end && e.g > 0.8281 && e.r == 0.0) {
        e = textureLod(edgesTex, texcoord, 0.0).rg;
        texcoord = vec2(2.0, 0.0) * metrics.xy + texcoord;
    }
    float offset = -(255.0 / 127.0) * searchLength(e, 0.5) + 3.25;
    return -metrics.x * offset + texcoord.x;
}

float searchYUp(vec2 texcoord, float end) {
    vec2 e = vec2(1.0, 0.0);
    while (texcoord.y > end && e.r > 0.8281 && e.g == 0.0) {
        e = textureLod(edgesTex, texcoord, 0.0).rg;
        texcoord = -vec2(0.0, 2.0) * metrics.xy + texcoord;
    }
    float offset = -(255.0 / 127.0) * searchLength(e.gr, 0.0) + 3.25;
    return metrics.y * offset + texcoord.y;
}

float searchYDown(vec2 texcoord, float end) {
    vec2 e = vec2(1.0, 0.0);
    while (texcoord.y < end && e.r > 0.8281 && e.g == 0.0) {
        e = textureLod(edgesTex, texcoord, 0.0).rg;
        texcoord = vec2(0.0, 2.0) * metrics.xy + texcoord;
    }
    float offset = -(255.0 / 127.0) * searchLength(e.gr, 0.5) + 3.25;
    return -metrics.y * offset + texcoord.y;
}

vec2 area(vec2 dist, float e1, float e2) {
    vec2 texcoord = vec2(SMAA_AREATEX_MAX_DISTANCE) * roundEven(4.0 * vec2(e1, e2)) + dist;
    texcoord = SMAA_AREATEX_PIXEL_SIZE * texcoord + 0.5 * SMAA_AREATEX_PIXEL_SIZE;
    return textureLod(areaTex, texcoord, 0.0).rg;
}

void detectHorizontalCornerPattern(inout vec2 weights, vec4 texcoord, vec2 d) {
    vec2 leftRight = step(d.xy, d.yx);
    vec2 rounding = (1.0 - SMAA_CORNER_ROUNDING_NORM) * leftRight;
    rounding /= leftRight.x + leftRight.y;
    vec2 factor = vec2(1.0);
    factor.x -= rounding.x * textureLodOffset(edgesTex, texcoord.xy, 0.0, ivec2(0, 1)).r;
    factor.x -= rounding.y * textureLodOffset(edgesTex, texcoord.zw, 0.0, ivec2(1, 1)).r;
    factor.y -= rounding.x * textureLodOffset(edgesTex, texcoord.xy, 0.0, ivec2(0, -2)).r;
    factor.y -= rounding.y * textureLodOffset(edgesTex, texcoord.zw, 0.0, ivec2(1, -2)).r;
    weights *= clamp(factor, 0.0, 1.0);
}

void detectVerticalCornerPattern(inout vec2 weights, vec4 texcoord, vec2 d) {
    vec2 leftRight = step(d.xy, d.yx);
    vec2 rounding = (1.0 - SMAA_CORNER_ROUNDING_NORM) * leftRight;
    rounding /= leftRight.x + leftRight.y;
    vec2 factor = vec2(1.0);
    factor.x -= rounding.x * textureLodOffset(edgesTex, texcoord.xy, 0.0, ivec2(1, 0)).g;
    factor.x -= rounding.y * textureLodOffset(edgesTex, texcoord.zw, 0.0, ivec2(1, 1)).g;
    factor.y -= rounding.x * textureLodOffset(edgesTex, texcoord.xy, 0.0, ivec2(-2, 0)).g;
    factor.y -= rounding.y * textureLodOffset(edgesTex, texcoord.zw, 0.0, ivec2(-2, 1)).g;
    weights *= clamp(factor, 0.0, 1.0);
}

vec4 blendingWeights(vec2 texcoord, vec2 pixcoord, vec4 offset[3], vec2 e) {
    vec4 weights = vec4(0.0);
    if (e.g > 0.0) {
        weights.rg = calculateDiagWeights(texcoord, e);
        if (weights.r == -weights.g) {
            vec2 d;
            vec3 coords;
            coords.x = searchXLeft(offset[0].xy, offset[2].x);
            coords.y = offset[1].y;
            d.x = coords.x;
            float e1 = textureLod(edgesTex, coords.xy, 0.0).r;
            coords.z = searchXRight(offset[0].zw, offset[2].y);
            d.y = coords.z;
            d = abs(roundEven(metrics.zz * d - pixcoord.xx));
            vec2 sqrtD = sqrt(d);
            float e2 = textureLodOffset(edgesTex, coords.zy, 0.0, ivec2(1, 0)).r;
            weights.rg = area(sqrtD, e1, e2);
            coords.y = texcoord.y;
            detectHorizontalCornerPattern(weights.rg, coords.xyzy, d);
        } else {
            e.r = 0.0;
        }
    }

    if (e.r > 0.0) {
        vec2 d;
        vec3 coords;
        coords.y = searchYUp(offset[1].xy, offset[2].z);
        coords.x = offset[0].x;
        d.x = coords.y;
        float e1 = textureLod(edgesTex, coords.xy, 0.0).g;
        coords.z = searchYDown(offset[1].zw, offset[2].w);
        d.y = coords.z;
        d = abs(roundEven(metrics.ww * d - pixcoord.yy));
        vec2 sqrtD = sqrt(d);
        float e2 = textureLodOffset(edgesTex, coords.xz, 0.0, ivec2(0, 1)).g;
        weights.ba = area(sqrtD, e1, e2);
        coords.x = texcoord.x;
        detectVerticalCornerPattern(weights.ba, coords.xyxz, d);
    }
    return weights;
}

void main() {
    ivec2 size = textureSize(edgesTex, 0);
    ivec2 position = clamp(ivec2(floor(v_uv * vec2(size))), ivec2(0), size - ivec2(1));
    metrics = vec4(vec2(1.0) / vec2(size), vec2(size));

    vec2 e = texelFetch(edgesTex, position, 0).rg;
    if (e.r == 0.0 && e.g == 0.0) {
        fragColor = vec4(0.0);
        return;
    }

    vec2 texcoord = (vec2(position) + vec2(0.5)) * metrics.xy;
    vec2 pixcoord = texcoord * metrics.zw;
    vec4 offset[3];
    offset[0] = metrics.xyxy * vec4(-0.25, -0.125, 1.25, -0.125) + texcoord.xyxy;
    offset[1] = metrics.xyxy * vec4(-0.125, -0.25, -0.125, 1.25) + texcoord.xyxy;
    offset[2] = metrics.xxyy *
        (vec4(-2.0, 2.0, -2.0, 2.0) * float(SMAA_MAX_SEARCH_STEPS)) +
        vec4(offset[0].xz, offset[1].yw);

    fragColor = blendingWeights(texcoord, pixcoord, offset, e);
}
)";

inline constexpr const char *kSmaaBlendFragmentShader = R"(#version 450
layout(std140, set = 0, binding = 0) uniform MakoSmaaUB {
    vec4 pad0;
};
layout(set = 0, binding = 1) uniform sampler2D colorTex;
layout(set = 0, binding = 2) uniform sampler2D blendTex;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 fragColor;

void movc(bvec2 cond, inout vec2 variable, vec2 value) {
    if (cond.x) variable.x = value.x;
    if (cond.y) variable.y = value.y;
}

void movc(bvec4 cond, inout vec4 variable, vec4 value) {
    movc(cond.xy, variable.xy, value.xy);
    movc(cond.zw, variable.zw, value.zw);
}

void main() {
    ivec2 size = textureSize(colorTex, 0);
    ivec2 position = clamp(ivec2(floor(v_uv * vec2(size))), ivec2(0), size - ivec2(1));
    vec4 metrics = vec4(vec2(1.0) / vec2(size), vec2(size));
    vec2 texcoord = (vec2(position) + vec2(0.5)) * metrics.xy;
    vec4 offset = metrics.xyxy * vec4(1.0, 0.0, 0.0, 1.0) + texcoord.xyxy;

    vec4 a;
    a.x = textureLod(blendTex, offset.xy, 0.0).a;
    a.y = textureLod(blendTex, offset.zw, 0.0).g;
    a.wz = textureLod(blendTex, texcoord, 0.0).xz;

    vec4 color;
    if (dot(a, vec4(1.0)) < 1e-5) {
        color = texelFetch(colorTex, position, 0);
    } else {
        bool h = max(a.x, a.z) > max(a.y, a.w);
        vec4 blendingOffset = vec4(0.0, a.y, 0.0, a.w);
        vec2 blendingWeight = a.yw;
        movc(bvec4(h), blendingOffset, vec4(a.x, 0.0, a.z, 0.0));
        movc(bvec2(h), blendingWeight, a.xz);
        blendingWeight /= dot(blendingWeight, vec2(1.0));
        vec4 blendingCoord = blendingOffset * vec4(metrics.xy, -metrics.xy) + texcoord.xyxy;
        color = blendingWeight.x * textureLod(colorTex, blendingCoord.xy, 0.0);
        color += blendingWeight.y * textureLod(colorTex, blendingCoord.zw, 0.0);
    }
    fragColor = color;
}
)";

} // namespace MakoPost
