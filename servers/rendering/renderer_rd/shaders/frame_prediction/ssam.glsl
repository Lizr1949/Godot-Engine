#[compute]

#version 450

#VERSION_DEFINES

// SSAM (Screen Space Aggregated Mesh) vertex reconstruction, ported from the Phase 1
// prototype. One thread per tile-corner grid vertex; edge rows/columns are anchored by the
// redraw VS. Interior vertices search their N x N tile of the previous-frame static depth for
// the maximum squared depth gradient, apply the Reverse-Z color-bleed correction (max depth =
// nearest foreground, min depth = farthest background) and reproject from the previous frame
// to the current frame using Reverse-Z depth (near = 1.0, far = 0.0).

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0, std140) uniform FrameParams {
	mat4 prev_inv_view_proj;
	mat4 curr_view_proj;
	mat4 curr_to_prev;
	vec4 viewport; // x=W, y=H, z=1/W, w=1/H
	vec4 params0; // x=tBleed, y=tDepth, z=tUv, w=tileSize
	vec4 params1; // x=debugMode, y=flags, z=frameCounter, w=gridW
	vec4 params2; // x=gridH, y=filterMode, z=reserved, w=reserved
};

layout(set = 0, binding = 1) uniform sampler2D cached_depth;

layout(set = 0, binding = 2, std430) writeonly buffer SsamVertices {
	vec4 vertices[];
};

const float kDepthEps = 1e-7;

ivec2 g_size;

float depth_at(ivec2 p) {
	ivec2 c = clamp(p, ivec2(0), g_size - 1);
	float d = texelFetch(cached_depth, c, 0).r;
	if (isnan(d) || isinf(d)) {
		return 0.0;
	}
	return clamp(d, 0.0, 1.0);
}

// Reprojects a previous-frame (uv, reverse-Z depth) pixel into current-frame NDC.
// Sky / far pixels (depth <= eps) are treated as points at infinity: unchanged screen
// position under camera translation (matches the Phase 1 prototype behavior).
vec4 reproject(vec2 uv, float depth) {
	if (depth <= kDepthEps) {
		return vec4(uv * 2.0 - 1.0, 0.0, 0.0);
	}
	vec4 prev_ndc = vec4(uv * 2.0 - 1.0, depth, 1.0);
	vec4 world_h = prev_inv_view_proj * prev_ndc;
	if (abs(world_h.w) < 1e-9) {
		return vec4(uv * 2.0 - 1.0, 0.0, 0.0);
	}
	vec3 world = world_h.xyz / world_h.w;
	vec4 clip = curr_view_proj * vec4(world, 1.0);
	if (abs(clip.w) < 1e-9) {
		return vec4(uv * 2.0 - 1.0, 0.0, 0.0);
	}
	vec3 ndc = clip.xyz / clip.w;
	return vec4(ndc.xy, 0.0, 1.0);
}

void main() {
	ivec2 g = ivec2(gl_GlobalInvocationID.xy);
	g_size = ivec2(viewport.xy);
	int grid_w = int(params1.w + 0.5);
	int grid_h = int(params2.x + 0.5);
	if (g.x >= grid_w || g.y >= grid_h) {
		return;
	}
	int tile_n = max(int(params0.w + 0.5), 1);
	uint index = uint(g.y) * uint(grid_w) + uint(g.x);

	bool edge = (g.x == 0) || (g.x == grid_w - 1) || (g.y == 0) || (g.y == grid_h - 1);
	if (edge) {
		vec2 uv = vec2(
				g.x == 0 ? 0.0 : (g.x == grid_w - 1 ? 1.0 : (float(g.x * tile_n) + 0.5) / viewport.x),
				g.y == 0 ? 0.0 : (g.y == grid_h - 1 ? 1.0 : (float(g.y * tile_n) + 0.5) / viewport.y));
		vertices[index] = vec4(uv * 2.0 - 1.0, uv);
		return;
	}

	// 1) Search the tile for the maximum squared depth gradient:
	//    (right - center)^2 + (bottom - center)^2.
	ivec2 origin = ivec2(g.x * tile_n, g.y * tile_n);
	float best_score = -1.0;
	ivec2 best_pixel = origin + ivec2(tile_n / 2);
	float best_depth = 0.0;
	for (int dy = 0; dy < tile_n; dy++) {
		for (int dx = 0; dx < tile_n; dx++) {
			ivec2 p = origin + ivec2(dx, dy);
			if (p.x >= g_size.x || p.y >= g_size.y) {
				continue;
			}
			float c = depth_at(p);
			float r = depth_at(p + ivec2(1, 0));
			float b = depth_at(p + ivec2(0, 1));
			float gx = r - c;
			float gy = b - c;
			float score = gx * gx + gy * gy;
			if (score > best_score) {
				best_score = score;
				best_pixel = p;
				best_depth = c;
			}
		}
	}

	vec2 center_uv = (vec2(best_pixel) + 0.5) / viewport.xy;
	vec4 base = reproject(center_uv, best_depth);
	vec2 out_ndc = base.xy;
	vec2 out_uv = center_uv;

	// 2) Color-bleeding correction (Reverse-Z aware). 3x3 neighborhood:
	//    max(depth) = nearest foreground, min(depth) = farthest background (0 = sky).
	float fg_depth = -1.0;
	float bg_depth = 2.0;
	vec2 fg_uv = center_uv;
	vec2 bg_uv = center_uv;
	for (int oy = -1; oy <= 1; oy++) {
		for (int ox = -1; ox <= 1; ox++) {
			ivec2 q = clamp(best_pixel + ivec2(ox, oy), ivec2(0), g_size - 1);
			float d = depth_at(q);
			vec2 uv = (vec2(q) + 0.5) / viewport.xy;
			if (d > fg_depth) {
				fg_depth = d;
				fg_uv = uv;
			}
			if (d < bg_depth) {
				bg_depth = d;
				bg_uv = uv;
			}
		}
	}

	float t_bleed = params0.x;
	if (fg_depth > kDepthEps && bg_depth < 1.5) {
		vec4 fg_ndc = reproject(fg_uv, fg_depth);
		vec4 bg_ndc = reproject(bg_uv, bg_depth);
		vec2 d_fg = fg_ndc.xy - (fg_uv * 2.0 - 1.0);
		vec2 d_bg = bg_ndc.xy - (bg_uv * 2.0 - 1.0);
		float len_fg = length(d_fg);
		float len_bg = length(d_bg);
		bool same_direction = len_fg > 1e-6 && len_bg > 1e-6 && dot(d_fg, d_bg) > 0.0;
		if (same_direction && len_fg > t_bleed && len_bg > t_bleed) {
			// Vertex uses the foreground clip position + background UV with a 1-pixel offset.
			vec2 delta = bg_uv - fg_uv;
			vec2 sign_dir = vec2(delta.x >= 0.0 ? 1.0 : -1.0, delta.y >= 0.0 ? 1.0 : -1.0);
			vec2 bg_offset_uv = bg_uv + sign_dir * viewport.zw;
			out_ndc = fg_ndc.xy;
			out_uv = clamp(bg_offset_uv, vec2(0.0), vec2(1.0));
		}
	}

	if (any(isnan(out_ndc)) || any(isinf(out_ndc)) || any(isnan(out_uv)) || any(isinf(out_uv))) {
		out_ndc = center_uv * 2.0 - 1.0;
		out_uv = center_uv;
	}
	vertices[index] = vec4(out_ndc, out_uv);
}
