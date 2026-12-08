// Copyright 2026 RewindBox contributors
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#version 450 core

// RewindBox: same-size copy of a color image, flips included (BlitHelper::BlitColor). texcoord is
// in source texels (full_screen_triangle.vert with the texel offset and signed texel extent of the
// source rectangle), so each pixel reads exactly the texel vkCmdBlitImage with NEAREST would.
layout(binding = 0) uniform sampler2D source_tex;

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

void main() {
    color = texelFetch(source_tex, ivec2(floor(texcoord)), 0);
}
