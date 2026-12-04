#version 300 es

precision highp float;

in vec4 v_color;
in vec2 v_texcoord;

uniform vec2 size;
uniform vec2 position;
uniform float radius_top_left;
uniform float radius_top_right;
uniform float radius_bottom_left;
uniform float radius_bottom_right;

uniform vec2 clip_size;
uniform vec2 clip_position;
uniform float clip_radius_top_left;
uniform float clip_radius_top_right;
uniform float clip_radius_bottom_left;
uniform float clip_radius_bottom_right;

out vec4 fragColor;

float corner_alpha(vec2 size, vec2 position, float round_tl, float round_tr, float round_bl, float round_br);

void main() {
    // The content shows where the ramp is 0: the one-pixel smoothstep starts on the box's edge and runs outward
    // (wexcomp, BGFX-1). Upstream started it inside the edge, so a driver with integer pixel centres (Mesa svga
    // under VirtualBox VMSVGA) faded the first left and top columns of every buffer and rounded rect.
    float quad_corner_alpha = corner_alpha(
        size,
        position,
        radius_top_left,
        radius_top_right,
        radius_bottom_left,
        radius_bottom_right
    );

    // Clipping
    float clip_corner_alpha = corner_alpha(
        clip_size - 1.0,
        clip_position + 0.5,
        clip_radius_top_left,
        clip_radius_top_right,
        clip_radius_bottom_left,
        clip_radius_bottom_right
    );

    fragColor = mix(v_color, vec4(0.0), quad_corner_alpha) * clip_corner_alpha;
}
