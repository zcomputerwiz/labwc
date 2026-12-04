#define SOURCE %d

#define SOURCE_TEXTURE_RGBA 1
#define SOURCE_TEXTURE_RGBX 2
#define SOURCE_TEXTURE_EXTERNAL 3

#if !defined(SOURCE)
#error "Missing shader preamble"
#endif

#if SOURCE == SOURCE_TEXTURE_EXTERNAL
#extension GL_OES_EGL_image_external : require
#endif

#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec2 v_texcoord;

#if SOURCE == SOURCE_TEXTURE_EXTERNAL
uniform samplerExternalOES tex;
#elif SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_RGBX
uniform sampler2D tex;
#endif

uniform float alpha;

uniform vec2 size;
uniform vec2 position;
uniform float radius_top_left;
uniform float radius_top_right;
uniform float radius_bottom_left;
uniform float radius_bottom_right;

uniform bool discard_transparent;

// Mica and acrylic (wexcomp): a luminosity blend of the sampled colour, then a colour blend of the tint, with the luma
// weights 0.30, 0.59, 0.11. material is (lightness, luminosity opacity, tint alpha), all 0..1. Off unless material_blend.
uniform bool material_blend;
uniform vec3 material;
uniform vec3 material_tint;

float material_luma(vec3 c) {
	return dot(c, vec3(0.30, 0.59, 0.11));
}

vec3 material_set_lum(vec3 c, float l) {
	c += l - material_luma(c);
	float n = min(min(c.r, c.g), c.b);
	float x = max(max(c.r, c.g), c.b);
	if (n < 0.0) {
		c = l + (c - l) * l / (l - n);
	}
	if (x > 1.0) {
		c = l + (c - l) * (1.0 - l) / (x - l);
	}
	return c;
}

vec4 sample_texture() {
#if SOURCE == SOURCE_TEXTURE_RGBA || SOURCE == SOURCE_TEXTURE_EXTERNAL
	return texture2D(tex, v_texcoord);
#elif SOURCE == SOURCE_TEXTURE_RGBX
	return vec4(texture2D(tex, v_texcoord).rgb, 1.0);
#endif
}

vec4 shaded_sample() {
	vec4 color = sample_texture();
	if (material_blend) {
		vec3 x = mix(color.rgb, material_set_lum(color.rgb, material.x), material.y);
		color.rgb = mix(x, material_set_lum(material_tint, material_luma(x)), material.z);
	}
	return color;
}

float corner_alpha(vec2 size, vec2 position, float round_tl, float round_tr, float round_bl, float round_br);

void main() {
    // The content shows where the ramp is 0: the one-pixel smoothstep starts on the box's edge and runs outward
    // (wexcomp, BGFX-1). Upstream started it inside the edge, so a driver with integer pixel centres (Mesa svga
    // under VirtualBox VMSVGA) faded the first left and top columns of every buffer and rounded rect.
    float corner_alpha = corner_alpha(
        size,
        position,
        radius_top_left,
        radius_top_right,
        radius_bottom_left,
        radius_bottom_right
    );
	gl_FragColor = mix(shaded_sample() * alpha, vec4(0.0), corner_alpha);

	if (discard_transparent && gl_FragColor.a == 0.0) {
		discard;
		return;
	}
}
