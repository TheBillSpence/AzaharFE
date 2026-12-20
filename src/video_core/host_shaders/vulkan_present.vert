// Copyright 2022 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#version 450 core
#extension GL_ARB_separate_shader_objects : enable

layout (location = 0) in vec2 vert_position;
layout (location = 1) in vec2 vert_tex_coord;
layout (location = 0) out vec2 frag_tex_coord;
#ifdef AZAHAR_FRAME_PAIR
layout (location = 1) flat out int frag_screen;
#endif

layout (push_constant, std140) uniform DrawInfo {
    mat4 modelview_matrix;
    vec4 i_resolution;
    vec4 o_resolution;
    int screen_id_l;
    int screen_id_r;
    int layer;
    int reverse_interlaced;
};

void main() {
    vec2 pos = vert_position;
    frag_tex_coord = vert_tex_coord;
#ifdef AZAHAR_FRAME_PAIR
    frag_screen = screen_id_l;
    if (gl_InstanceIndex == 1) {
        bool right = (gl_VertexIndex & 1) != 0;
        bool bottom = (gl_VertexIndex & 2) != 0;
        pos = vec2(right ? i_resolution.z : i_resolution.x,
                   bottom ? i_resolution.w : i_resolution.y);
        if (layer == 2) {
            frag_tex_coord = vec2(bottom ? o_resolution.z : o_resolution.x,
                                  right ? o_resolution.w : o_resolution.y);
        } else {
            frag_tex_coord = vec2(right ? o_resolution.z : o_resolution.x,
                                  bottom ? o_resolution.y : o_resolution.w);
        }
        frag_screen = 2;
    }
#endif
    vec4 position = vec4(pos, 0.0, 1.0) * modelview_matrix;
    gl_Position = vec4(position.x, position.y, 0.0, 1.0);
}
