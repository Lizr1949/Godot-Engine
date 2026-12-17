#[vertex]

#version 450

#VERSION_DEFINES

// Pass 2 VS: SSAM redraw. Reads the reconstructed vertex (reprojected NDC + sample UV) from
// the SSAM storage buffer by index (gl_VertexIndex == index buffer value) and hard-anchors
// the four screen-border rows/columns so no edge pixels are lost and no cracks appear along
// the screen border. The pipeline is created without a vertex format (procedural/indexed
// draw), so no vertex buffer is bound.

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec2 v_ndc;

layout(set = 0, binding = 0, std140) uniform FrameParams {
	mat4 prev_inv_view_proj;
	mat4 curr_view_proj;
	mat4 curr_to_prev;
	vec4 viewport;
	vec4 params0;
	vec4 params1;
	vec4 params2;
};

layout(set = 0, binding = 3, std430) readonly buffer SsamVertices {
	vec4 vertices[];
};

void main() {
	int idx = gl_VertexIndex;
	vec4 v = vertices[idx];
	vec2 ndc = v.xy;
	vec2 uv = v.zw;

	int grid_w = int(params1.w + 0.5);
	int grid_h = int(params2.x + 0.5);
	int gx = idx % grid_w;
	int gy = idx / grid_w;

	if (gx == 0) {
		ndc.x = -1.0;
		uv.x = 0.0;
	}
	if (gx == grid_w - 1) {
		ndc.x = 1.0;
		uv.x = 1.0;
	}
	if (gy == 0) {
		ndc.y = -1.0;
		uv.y = 0.0;
	}
	if (gy == grid_h - 1) {
		ndc.y = 1.0;
		uv.y = 1.0;
	}

	v_ndc = ndc;
	v_uv = uv;
	gl_Position = vec4(ndc, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

// Pass 2 PS: depth reprojection + shear-distortion correction + cached color lookup.
// 1) Sample cached_depth at the rasterized UV and reproject it to the current frame
//    (Reverse-Z: 1 = near, 0 = far) for the high-precision current-frame depth.
// 2) Reproject the fragment position back to frame k-1; if the depth matches the cached depth
//    and the UV moved more than tUv, replace the rasterized UV with the reprojected UV.
// 3) Sample cached_color (Bilinear, or 4x4 Catmull-Rom bicubic when filterMode == 1) and
//    write color + gl_FragDepth (hardware depth test resolves overlap).

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_ndc;

layout(location = 0) out vec4 frag_color;

layout(set = 0, binding = 0, std140) uniform FrameParams {
	mat4 prev_inv_view_proj;
	mat4 curr_view_proj;
	mat4 curr_to_prev;
	vec4 viewport;
	vec4 params0;
	vec4 params1;
	vec4 params2;
};

layout(set = 0, binding = 1) uniform sampler2D cached_color;
layout(set = 0, binding = 2) uniform sampler2D cached_depth;

const float kDepthEps = 1e-7;

vec4 cubic_weights(float t) {
	float t2 = t * t;
	float t3 = t2 * t;
	return vec4(-0.5 * t3 + t2 - 0.5 * t,
			1.5 * t3 - 2.5 * t2 + 1.0,
			-1.5 * t3 + 2.0 * t2 + 0.5 * t,
			0.5 * t3 - 0.5 * t2);
}

vec4 sample_bicubic(sampler2D tex, vec2 uv, vec2 tex_size) {
	vec2 pos = uv * tex_size - 0.5;
	vec2 base = floor(pos);
	vec2 f = pos - base;
	vec4 wx = cubic_weights(f.x);
	vec4 wy = cubic_weights(f.y);
	ivec2 max_coord = ivec2(tex_size) - 1;
	vec4 sum = vec4(0.0);
	for (int j = 0; j < 4; j++) {
		int yy = clamp(int(base.y) + j - 1, 0, max_coord.y);
		vec4 row_sum = vec4(0.0);
		for (int i = 0; i < 4; i++) {
			int xx = clamp(int(base.x) + i - 1, 0, max_coord.x);
			row_sum += wx[i] * texelFetch(tex, ivec2(xx, yy), 0);
		}
		sum += wy[j] * row_sum;
	}
	return max(sum, vec4(0.0));
}

void main() {
	vec2 uv = clamp(v_uv, vec2(0.0), vec2(1.0));
	float prev_depth = texture(cached_depth, uv).r;
	if (isnan(prev_depth) || isinf(prev_depth)) {
		prev_depth = 0.0;
	}
	int filter_mode = int(params2.y + 0.5);

	if (prev_depth <= kDepthEps) {
		// Sky / far plane: keep the cached color, write far depth 0.
		gl_FragDepth = 0.0;
		frag_color = (filter_mode == 1) ? sample_bicubic(cached_color, uv, viewport.xy) : texture(cached_color, uv);
		return;
	}

	vec4 prev_ndc = vec4(uv * 2.0 - 1.0, prev_depth, 1.0);
	vec4 world_h = prev_inv_view_proj * prev_ndc;
	vec3 world = world_h.xyz / max(world_h.w, 1e-9);
	vec4 clip_curr = curr_view_proj * vec4(world, 1.0);
	if (abs(clip_curr.w) < 1e-9) {
		gl_FragDepth = 0.0;
		frag_color = texture(cached_color, uv);
		return;
	}
	vec3 ndc_curr = clip_curr.xyz / clip_curr.w;
	float out_depth = clamp(ndc_curr.z, 0.0, 1.0);

	// Shear correction: k -> k-1 inverse reprojection of this fragment.
	vec2 sample_uv = uv;
	float t_depth = params0.y;
	float t_uv = params0.z;
	vec4 curr_clip = vec4(v_ndc, out_depth, 1.0);
	vec4 prev_clip = curr_to_prev * curr_clip;
	if (abs(prev_clip.w) > 1e-9) {
		vec3 prev_ndc_back = prev_clip.xyz / prev_clip.w;
		vec2 prev_uv_back = prev_ndc_back.xy * 0.5 + 0.5;
		float depth_diff = abs(prev_ndc_back.z - prev_depth);
		float uv_move = length((prev_uv_back - uv) * 2.0);
		if (depth_diff < t_depth && uv_move > t_uv && prev_uv_back.x >= 0.0 && prev_uv_back.x <= 1.0 &&
				prev_uv_back.y >= 0.0 && prev_uv_back.y <= 1.0) {
			sample_uv = prev_uv_back;
		}
	}

	vec2 clamped_uv = clamp(sample_uv, vec2(0.0), vec2(1.0));
	vec4 color = (filter_mode == 1) ? sample_bicubic(cached_color, clamped_uv, viewport.xy) : texture(cached_color, clamped_uv);
	gl_FragDepth = out_depth;
	frag_color = color;
}
