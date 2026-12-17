/**************************************************************************/
/*  frame_prediction.h                                                     */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/shaders/frame_prediction/cache_copy.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/frame_prediction/debug_blit.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/frame_prediction/debug_lines.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/frame_prediction/ssam.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/frame_prediction/warp.glsl.gen.h"
#include "servers/rendering/rendering_device.h"

namespace RendererRD {

// SSAM frame prediction (Phase 2, godot 4.7.1 source-level integration, mode 1: 1:1
// alternating render frame / prediction frame). Controlled exclusively through the
// u_frame_prediction_* global shader parameters declared by the project; disabled by
// default and completely zero-cost (no textures, no draws, no branches taken) while off.
class FramePredictionEffect {
public:
	// VisualInstance3D layer bit 19 (layer 20) marks dynamic roots.
	static constexpr uint32_t DYNAMIC_LAYER_BIT = 1u << 19;
	// Stage 3.1: MSAA 1x / 2x / 4x / 8x pipeline cache slots matching RSE::ViewportMSAA.
	static constexpr int MAX_MSAA_MODES = 4;

	void init();
	void finalize();

	// Called once per main-view _render_scene. Reads the global params, advances the frame
	// parity, evaluates the fallback guard and prepares the uniform block. Returns false
	// when the feature is disabled (all integration hooks then take the stock path).
	bool begin_frame(const Transform3D &p_cam_transform, const Projection &p_cam_projection, const Vector2 &p_taa_jitter, bool p_is_main_view, int p_viewport_w, int p_viewport_h);

	bool is_active() const { return active; }
	bool is_prediction_frame() const { return prediction_frame; }
	bool is_fallback_frame() const { return active && fallback_frame; }
	bool is_probe_frame() const { return active && probe_mode; }
	int get_debug_mode() const { return params.debug_mode; }

	// Render frame: snapshot the clean static color + depth (after static opaque + sky,
	// before the dynamic opaque bucket) into the persistent cache.
	void capture_static(RID p_color_texture, RID p_depth_texture);

	// Render frame probe (only in probe mode): warp the previous static cache into the
	// probe textures with the current camera matrices and export truth/pred raw pairs.
	void run_probe(RID p_truth_color_texture, RID p_truth_depth_texture);

	// Prediction frame: SSAM compute + warp draw directly into the engine color+depth buffers
	// (single-sample or MSAA color+depth matching p_msaa_mode).
	void run_prediction(RID p_color_texture, RID p_depth_texture, int p_msaa_mode = 0);

	// Debug overlay (F6): 1 = cache color preview, 2 = SSAM wireframe. Drawn on top of the
	// engine color buffer only when debug mode is active.
	void run_debug_overlay(RID p_color_texture, RID p_depth_texture, int p_msaa_mode = 0);

	// End of frame: publish debug/gpu_ms global params and update stored history.
	void end_frame(int p_static_elements_drawn, bool p_shadow_pass_ran);

private:
	struct FrameParams {
		float prev_inv_view_proj[16];
		float curr_view_proj[16];
		float curr_to_prev[16];
		float viewport[4];
		float params0[4]; // x=tBleed, y=tDepth, z=tUv, w=tileSize
		float params1[4]; // x=debugMode, y=flags, z=frameCounter, w=gridW
		float params2[4]; // x=gridH, y=filterMode, z=reserved, w=reserved
	};

	struct Params {
		bool enabled = false;
		int tile_size = 16;
		int filter_mode = 0;
		int debug_mode = 0;
		float t_bleed = 0.002f;
		float t_depth = 0.001f;
		float t_uv = 0.002f;
		float fallback_pos = 20.0f; // hard teleport cap (m/frame)
		float fallback_rot = 3.0f;
		float fallback_fov = 0.5f;
		float fallback_screen_ndc = 0.06f; // screen-space reference-point displacement threshold
		bool publish_stats = false;
		int invalidate_epoch = 0;
		bool frame_pacing_enabled = false;
		float frame_pacing_target_hz = 0.0f;
	};

	Params params;
	bool initialized = false;
	bool active = false;
	bool prediction_frame = false;
	bool fallback_frame = false;
	bool probe_mode = false;
	bool has_history = false;
	int width = 0;
	int height = 0;
	int grid_w = 0;
	int grid_h = 0;
	int frame_counter = 0;
	int probe_pair_counter = 0;
	int allocated_tile_size = 0;
	bool probe_format_warned = false;

	Vector3 fallback_ref_world;
	bool fallback_ref_valid = false;
	Transform3D prev_cam_transform;
	Projection prev_cam_projection;
	Vector2 prev_taa_jitter;
	float prev_fov = 0.0f;
	Transform3D curr_cam_transform;
	Projection curr_cam_projection;
	Vector2 curr_taa_jitter;
	Transform3D cache_cam_transform;
	Projection cache_cam_projection;
	Vector2 cache_taa_jitter;
	RID cache_src_color;
	RID cache_src_depth;
	RID cache_copy_set;
	RID probe_copy_set;

	// statistics
	int last_static_elements = 0;
	bool last_shadow_pass = false;
	int fallback_count = 0;
	int last_invalidate_epoch = 0;
	int last_msaa_mode = 0;
	uint64_t last_frame_end_usec = 0;
	double ema_render_frame_usec = 0.0;

	// GPU timestamps (previous frame)
	float gpu_ssam_ms = 0.0f;
	float gpu_warp_ms = 0.0f;
	bool gpu_valid = false;

	// shaders
	SsamShaderRD ssam_shader;
	RID ssam_version;
	RID ssam_pipeline;
	WarpShaderRD warp_shader;
	RID warp_version;
	PipelineCacheRD warp_pipelines[MAX_MSAA_MODES];
	CacheCopyShaderRD cache_copy_shader;
	RID cache_copy_version;
	PipelineCacheRD cache_copy_pipelines;
	DebugBlitShaderRD debug_blit_shader;
	RID debug_blit_version;
	PipelineCacheRD debug_blit_pipelines[MAX_MSAA_MODES];
	DebugLinesShaderRD debug_lines_shader;
	RID debug_lines_version;
	PipelineCacheRD debug_lines_pipelines[MAX_MSAA_MODES];
	RID ssam_shader_rid;
	RID warp_shader_rid;
	RID cache_copy_shader_rid;
	RID debug_blit_shader_rid;
	RID debug_lines_shader_rid;

	// resources tied to viewport size
	RID ubo;
	RID sampler_linear;
	RID sampler_nearest;
	RID cache_color;
	RID cache_depth;
	RID ssam_buffer;
	RID cache_framebuffer;
	RID warp_framebuffer;
	RID warp_fb_color;
	RID warp_fb_depth;
	RID probe_color;
	RID probe_depth;
	RID probe_framebuffer;
	RID probe_truth_color;
	RID probe_truth_depth;
	RID probe_truth_framebuffer;
	RID triangle_index_buffer;
	RID triangle_index_array;
	RID line_index_buffer;
	RID line_index_array;
	uint32_t triangle_index_count = 0;
	uint32_t line_index_count = 0;
	RID set_ssam;
	RID set_warp;
	RID set_debug_blit;
	RID set_debug_lines;

	FrameParams frame_params;

	void _read_params();
	void _ensure_size(int p_width, int p_height);
	void _free_size_resources();
	void _fill_params(const Transform3D &p_prev_xf, const Projection &p_prev_proj, const Vector2 &p_prev_jitter, const Transform3D &p_curr_xf, const Projection &p_curr_proj, const Vector2 &p_curr_jitter);
	RID _make_texture(RD::DataFormat p_format, int p_w, int p_h, uint32_t p_usage_bits);
	void _create_index_buffers();
	void _create_uniform_sets();
	void _submit_ssam_and_warp(RID p_framebuffer);
	void _publish_debug();
	void _update_gpu_timestamps();
	void _export_probe_pair(RID p_truth_color_texture);
	RID _get_copy_set(RID p_color_texture, RID p_depth_texture, bool p_probe);
};

} // namespace RendererRD
