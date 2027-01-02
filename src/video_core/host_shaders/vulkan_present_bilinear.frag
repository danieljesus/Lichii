// SPDX-License-Identifier: GPL-3.0-or-later

#version 460 core

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec4 color;
layout(binding = 0) uniform sampler2D color_texture;

struct ScreenRectVertex {
    vec2 position;
    vec2 tex_coord;
};
layout(push_constant) uniform PushConstants {
    mat4 modelview_matrix;
    ScreenRectVertex vertices[4];
};

void main() {
    vec2 a = vertices[0].tex_coord;
    vec2 b = vertices[3].tex_coord;
    vec2 centre = (a + b) * 0.5;
    vec2 texel = 1.0 / vec2(textureSize(color_texture, 0));
    vec2 radius = max(abs(b - a) - texel, vec2(0.0)) * 0.5;
    color = texture(color_texture, clamp(frag_tex_coord, centre - radius, centre + radius));
}
