// Copyright 2022-2024 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#version 450 core
#extension GL_ARB_separate_shader_objects : enable

layout (location = 0) in vec2 frag_tex_coord;
#ifdef AZAHAR_FRAME_PAIR
layout (location = 1) flat in int frag_screen;
#endif
layout (location = 0) out vec4 color;

layout (push_constant, std140) uniform DrawInfo {
    mat4 modelview_matrix;
    vec4 i_resolution;
    vec4 o_resolution;
    int screen_id_l;
    int screen_id_r;
    int layer;
    int reverse_interlaced;
};

layout (set = 0, binding = 0) uniform sampler2D screen_textures[3];

vec4 GetScreen(int screen_id) {
#ifdef ARRAY_DYNAMIC_INDEX
    return texture(screen_textures[screen_id], frag_tex_coord);
#else
    switch (screen_id) {
    case 0:
        return texture(screen_textures[0], frag_tex_coord);
    case 1:
        return texture(screen_textures[1], frag_tex_coord);
    case 2:
        return texture(screen_textures[2], frag_tex_coord);
    }
#endif
}

void main() {
#ifdef AZAHAR_FRAME_PAIR
    // Fixed descriptor indices also work on devices lacking nonuniform indexing.
    // Presentation samplers have only level zero and equal min/mag filters.
    switch (frag_screen) {
    case 0: color = textureLod(screen_textures[0], frag_tex_coord, 0.0); break;
    case 1: color = textureLod(screen_textures[1], frag_tex_coord, 0.0); break;
    default: color = textureLod(screen_textures[2], frag_tex_coord, 0.0); break;
    }
#else
    color = GetScreen(screen_id_l);
#endif
}
