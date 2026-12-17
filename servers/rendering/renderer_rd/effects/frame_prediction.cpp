/**************************************************************************/
/*  frame_prediction.cpp                                                   */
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

#include "frame_prediction.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"

using namespace RendererRD;

static Vector4 _get_setting_vec4(const StringName &p_name) {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (ps && ps->has_setting(p_name)) {
		Variant v = ps->get_setting(p_name);
		if (v.get_type() == Variant::VECTOR4) {
			return v;
		}
	}
	return Vector4();
}

static String _fp_user_file(const String &p_name) {
	return ProjectSettings::get_singleton()->globalize_path("user://" + p_name);
}

static void _copy_projection_to_floats(const Projection &p_projection, float *r_out) {
	for (int c = 0; c < 4; c++) {
		const Vector4 col = p_projection.columns[c];
		r_out[c * 4 + 0] = col.x;
		r_out[c * 4 + 1] = col.y;
		r_out[c * 4 + 2] = col.z;
		r_out[c * 4 + 3] = col.w;
	}
}

static inline float _half_to_float(uint16_t h) {
	uint32_t sign = (uint32_t)(h >> 15) << 31;
	uint32_t exp = (h >> 10) & 0x1F;
	uint32_t mant = h & 0x3FF;
	uint32_t f;
	if (exp == 0) {
		if (mant == 0) {
			f = sign;
		} else {
			float v = (float)mant / 1024.0f;
			v *= Math::pow(2.0f, -14.0f);
			return sign ? -v : v;
		}
	} else if (exp == 31) {
		f = sign | 0x7F800000u | (mant << 13);
	} else {
		f = sign | ((exp + 112) << 23) | (mant << 13);
	}
	float out;
	memcpy(&out, &f, sizeof(float));
	return out;
}

static inline uint8_t _float_to_srgb8(float v) {
	if (Math::is_nan(v) || v < 0.0f) {
		v = 0.0f;
	}
	if (v > 1.0f) {
		v = 1.0f;
	}
	float s = Math::pow(v, 1.0f / 2.2f);
	int i = (int)Math::round(s * 255.0f);
	return (uint8_t)CLAMP(i, 0, 255);
}

void FramePredictionEffect::init() {
	ssam_shader.initialize(Vector<String>{ "" });
	ssam_version = ssam_shader.version_create();
	ssam_pipeline = RD::get_singleton()->compute_pipeline_create(ssam_shader.version_get_shader(ssam_version, 0));

	warp_shader.initialize(Vector<String>{ "" });
	warp_version = warp_shader.version_create();
	cache_copy_shader.initialize(Vector<String>{ "" });
	cache_copy_version = cache_copy_shader.version_create();
	debug_blit_shader.initialize(Vector<String>{ "" });
	debug_blit_version = debug_blit_shader.version_create();
	debug_lines_shader.initialize(Vector<String>{ "" });
	debug_lines_version = debug_lines_shader.version_create();

	RD::PipelineRasterizationState raster;
	raster.cull_mode = RD::POLYGON_CULL_DISABLED;
	raster.front_face = RD::POLYGON_FRONT_FACE_CLOCKWISE;
	raster.line_width = 1.0f;
	RD::PipelineMultisampleState multisample;
	RD::PipelineDepthStencilState depth_disabled;
	RD::PipelineDepthStencilState depth_greater;
	depth_greater.enable_depth_test = true;
	depth_greater.enable_depth_write = true;
	depth_greater.depth_compare_operator = RD::COMPARE_OP_GREATER_OR_EQUAL;

	static const RD::TextureSamples msaa_samples[MAX_MSAA_MODES] = {
		RD::TEXTURE_SAMPLES_1,
		RD::TEXTURE_SAMPLES_2,
		RD::TEXTURE_SAMPLES_4,
		RD::TEXTURE_SAMPLES_8,
	};
	for (int m = 0; m < MAX_MSAA_MODES; m++) {
		RD::PipelineMultisampleState ms;
		ms.sample_count = msaa_samples[m];
		warp_pipelines[m].setup(warp_shader.version_get_shader(warp_version, 0), RD::RENDER_PRIMITIVE_TRIANGLES, raster, ms, depth_greater, RD::PipelineColorBlendState::create_disabled(1));
		debug_blit_pipelines[m].setup(debug_blit_shader.version_get_shader(debug_blit_version, 0), RD::RENDER_PRIMITIVE_TRIANGLES, raster, ms, depth_disabled, RD::PipelineColorBlendState::create_disabled(1));
		debug_lines_pipelines[m].setup(debug_lines_shader.version_get_shader(debug_lines_version, 0), RD::RENDER_PRIMITIVE_LINES, raster, ms, depth_disabled, RD::PipelineColorBlendState::create_disabled(1));
	}
	cache_copy_pipelines.setup(cache_copy_shader.version_get_shader(cache_copy_version, 0), RD::RENDER_PRIMITIVE_TRIANGLES, raster, multisample, depth_disabled, RD::PipelineColorBlendState::create_disabled(2));

	// Capability handshake: the patched engine announces itself through a tiny marker file so
	// the game can pick the engine path without any new C# bindings. Runtime parameters flow
	// the other way through ProjectSettings ("frame_prediction/params" etc).
	{
		Ref<FileAccess> f = FileAccess::open(_fp_user_file("frame_prediction_caps.txt"), FileAccess::WRITE);
		if (f.is_valid()) {
			// "1 <pid> msaa=1 motion=1" advertises Stage 3.1 MSAA + FSR2/TAA motion-pass synergy.
			f->store_line("1 " + itos(OS::get_singleton()->get_process_id()) + " msaa=1 motion=1");
		}
	}
	initialized = true;
}

void FramePredictionEffect::finalize() {
	if (!initialized) {
		return;
	}
	_free_size_resources();
	if (ssam_version.is_valid()) {
		ssam_shader.version_free(ssam_version);
		ssam_version = RID();
	}
	if (warp_version.is_valid()) {
		warp_shader.version_free(warp_version);
		warp_version = RID();
	}
	if (cache_copy_version.is_valid()) {
		cache_copy_shader.version_free(cache_copy_version);
		cache_copy_version = RID();
	}
	if (debug_blit_version.is_valid()) {
		debug_blit_shader.version_free(debug_blit_version);
		debug_blit_version = RID();
	}
	if (debug_lines_version.is_valid()) {
		debug_lines_shader.version_free(debug_lines_version);
		debug_lines_version = RID();
	}
	if (ssam_pipeline.is_valid()) {
		RD::get_singleton()->free_rid(ssam_pipeline);
		ssam_pipeline = RID();
	}
}

void FramePredictionEffect::_read_params() {
	params = Params();
	Vector4 v = _get_setting_vec4(StringName("frame_prediction/params"));
	params.enabled = v.x > 0.5f;
	params.tile_size = ((int)v.y == 8) ? 8 : 16;
	params.filter_mode = (int)v.z;
	params.debug_mode = CLAMP((int)v.w, 0, 4);
	if (!params.enabled) {
		return;
	}
	Vector4 vt = _get_setting_vec4(StringName("frame_prediction/tuning"));
	params.t_bleed = vt.x;
	params.t_depth = vt.y;
	params.t_uv = vt.z;
	Vector4 vf = _get_setting_vec4(StringName("frame_prediction/fallback"));
	params.fallback_pos = vf.x > 0.0f ? vf.x : 20.0f;
	params.fallback_rot = vf.y > 0.0f ? vf.y : 3.0f;
	params.fallback_fov = vf.z > 0.0f ? vf.z : 0.5f;
	params.fallback_screen_ndc = vf.w > 0.0f ? vf.w : 0.06f;
	params.publish_stats = vt.w > 0.5f;
	Vector4 vc = _get_setting_vec4(StringName("frame_prediction/control"));
	params.invalidate_epoch = (int)vc.x;
	params.frame_pacing_enabled = vc.y > 0.5f;
	params.frame_pacing_target_hz = vc.z > 0.0f ? vc.z : 0.0f;
}

bool FramePredictionEffect::begin_frame(const Transform3D &p_cam_transform, const Projection &p_cam_projection, const Vector2 &p_taa_jitter, bool p_is_main_view, int p_viewport_w, int p_viewport_h) {
	if (!initialized) {
		init();
	}
	_read_params();
	probe_mode = params.enabled && params.debug_mode == 4;
	if (!params.enabled || !p_is_main_view || p_viewport_w <= 0 || p_viewport_h <= 0) {
		active = false;
		prediction_frame = false;
		fallback_frame = false;
		return false;
	}
	active = true;
	curr_cam_transform = p_cam_transform;
	curr_cam_projection = p_cam_projection;
	curr_taa_jitter = p_taa_jitter;

	if (p_viewport_w != width || p_viewport_h != height || params.tile_size != allocated_tile_size) {
		width = p_viewport_w;
		height = p_viewport_h;
		allocated_tile_size = params.tile_size;
		_ensure_size(width, height);
	}

	_update_gpu_timestamps();

	bool fallback = !has_history || !cache_color.is_valid();
	if (params.invalidate_epoch != last_invalidate_epoch) {
		last_invalidate_epoch = params.invalidate_epoch;
		fallback = true;
	}
	if (!fallback) {
		float pos_delta = p_cam_transform.origin.distance_to(prev_cam_transform.origin);
		Vector3 fwd_curr = -p_cam_transform.basis.get_column(Vector3::AXIS_Z);
		Vector3 fwd_prev = -prev_cam_transform.basis.get_column(Vector3::AXIS_Z);
		float dot = CLAMP(fwd_curr.normalized().dot(fwd_prev.normalized()), -1.0f, 1.0f);
		float angle_deg = Math::rad_to_deg(Math::acos(dot));
		float fov = p_cam_projection.get_fov();
		float fov_delta = Math::abs(fov - prev_fov);

		// Distance/screen-adaptive motion guard: project the previous frame's screen-center
		// reference world point with the previous and current corrected view-projection and
		// compare NDC displacement. This scales naturally with zoom/view distance (fast high
		// pans stay well below the threshold, while teleports/cuts jump far).
		float screen_delta = 0.0f;
		if (fallback_ref_valid) {
			Projection correction;
			correction.set_depth_correction(true);
			Projection prev_vp = correction * prev_cam_projection * Projection(prev_cam_transform.affine_inverse());
			Projection curr_vp = correction * p_cam_projection * Projection(p_cam_transform.affine_inverse());
			Vector4 ref4(fallback_ref_world.x, fallback_ref_world.y, fallback_ref_world.z, 1.0f);
			Vector4 prev_clip = prev_vp.xform(ref4);
			Vector4 curr_clip = curr_vp.xform(ref4);
			if (Math::abs(prev_clip.w) > 1e-6f && Math::abs(curr_clip.w) > 1e-6f && prev_clip.w * curr_clip.w > 0.0f) {
				Vector2 prev_ndc(prev_clip.x / prev_clip.w, prev_clip.y / prev_clip.w);
				Vector2 curr_ndc(curr_clip.x / curr_clip.w, curr_clip.y / curr_clip.w);
				screen_delta = MAX(Math::abs(curr_ndc.x - prev_ndc.x), Math::abs(curr_ndc.y - prev_ndc.y));
			}
		}

		if (pos_delta > params.fallback_pos || screen_delta > params.fallback_screen_ndc ||
				angle_deg > params.fallback_rot || fov_delta > params.fallback_fov) {
			fallback = true;
		}
	}

	// Update the screen-center reference world point (previous-frame camera ray vs ground y=0).
	{
		Vector3 fwd = -p_cam_transform.basis.get_column(Vector3::AXIS_Z);
		Vector3 origin = p_cam_transform.origin;
		if (fwd.y < -0.05f && origin.y > 0.0f) {
			float t = -origin.y / fwd.y;
			fallback_ref_world = origin + fwd * t;
		} else {
			fallback_ref_world = origin + fwd * 100.0f;
		}
		fallback_ref_valid = true;
	}
	fallback_frame = fallback;
	if (fallback) {
		fallback_count++;
	}

	// 1:1 alternation: render frame (even), prediction frame (odd).
	prediction_frame = !fallback && (frame_counter % 2 == 1);

	_fill_params(prev_cam_transform, prev_cam_projection, prev_taa_jitter, p_cam_transform, p_cam_projection, p_taa_jitter);

	// Per-frame camera history (used by the fallback guard on the next frame).
	prev_cam_transform = p_cam_transform;
	prev_cam_projection = p_cam_projection;
	prev_taa_jitter = p_taa_jitter;
	prev_fov = p_cam_projection.get_fov();
	has_history = true;
	return true;
}

void FramePredictionEffect::_fill_params(const Transform3D &p_prev_xf, const Projection &p_prev_proj, const Vector2 &p_prev_jitter, const Transform3D &p_curr_xf, const Projection &p_curr_proj, const Vector2 &p_curr_jitter) {
	// scene_data->cam_projection is the raw projection; the engine's actual render projection
	// is correction * cam_projection where correction = set_depth_correction(flip_y=true) +
	// add_jitter_offset(taa_jitter) (matching RenderSceneDataRD::get_cam_projection()).
	Projection prev_corr;
	prev_corr.set_depth_correction(true);
	prev_corr.add_jitter_offset(p_prev_jitter);
	Projection curr_corr;
	curr_corr.set_depth_correction(true);
	curr_corr.add_jitter_offset(p_curr_jitter);
	Projection curr_proj_c = curr_corr * p_curr_proj;
	Projection prev_proj_c = prev_corr * p_prev_proj;
	Projection curr_vp = curr_proj_c * Projection(p_curr_xf.affine_inverse());
	Projection prev_vp = prev_proj_c * Projection(p_prev_xf.affine_inverse());
	Projection prev_inv = prev_vp.inverse();
	Projection curr_to_prev = prev_vp * curr_vp.inverse();

	_copy_projection_to_floats(prev_inv, frame_params.prev_inv_view_proj);
	_copy_projection_to_floats(curr_vp, frame_params.curr_view_proj);
	_copy_projection_to_floats(curr_to_prev, frame_params.curr_to_prev);

	frame_params.viewport[0] = (float)width;
	frame_params.viewport[1] = (float)height;
	frame_params.viewport[2] = width > 0 ? 1.0f / (float)width : 0.0f;
	frame_params.viewport[3] = height > 0 ? 1.0f / (float)height : 0.0f;

	frame_params.params0[0] = params.t_bleed;
	frame_params.params0[1] = params.t_depth;
	frame_params.params0[2] = params.t_uv;
	frame_params.params0[3] = (float)params.tile_size;

	frame_params.params1[0] = (float)(params.debug_mode % 4);
	frame_params.params1[1] = 0.0f;
	frame_params.params1[2] = (float)frame_counter;
	frame_params.params1[3] = (float)grid_w;

	frame_params.params2[0] = (float)grid_h;
	frame_params.params2[1] = (float)params.filter_mode;
	frame_params.params2[2] = 0.0f;
	frame_params.params2[3] = 0.0f;

	if (ubo.is_valid()) {
		RD::get_singleton()->buffer_update(ubo, 0, sizeof(FrameParams), &frame_params);
	}
}

RID FramePredictionEffect::_make_texture(RD::DataFormat p_format, int p_w, int p_h, uint32_t p_usage_bits) {
	RD::TextureFormat tf;
	tf.format = p_format;
	tf.width = p_w;
	tf.height = p_h;
	tf.depth = 1;
	tf.array_layers = 1;
	tf.mipmaps = 1;
	tf.texture_type = RD::TEXTURE_TYPE_2D;
	tf.samples = RD::TEXTURE_SAMPLES_1;
	tf.usage_bits = p_usage_bits;
	return RD::get_singleton()->texture_create(tf, RD::TextureView());
}

void FramePredictionEffect::_free_size_resources() {
	RD *rd = RD::get_singleton();
	if (!rd) {
		return;
	}
	// Order matters: uniform sets -> framebuffers -> index arrays -> buffers -> textures.
	// Uniform sets and framebuffers that reference external RenderSceneBuffersRD textures
	// (e.g. cache_copy_set, probe_copy_set, warp_framebuffer) may already have been
	// auto-freed by RenderingDevice dependency tracking when viewport buffers reallocate.
	const RID uniform_sets[] = { set_ssam, set_warp, set_debug_blit, set_debug_lines, cache_copy_set, probe_copy_set };
	for (const RID &rid : uniform_sets) {
		if (rid.is_valid() && rd->uniform_set_is_valid(rid)) {
			rd->free_rid(rid);
		}
	}
	const RID framebuffers[] = { cache_framebuffer, warp_framebuffer, probe_framebuffer, probe_truth_framebuffer };
	for (const RID &rid : framebuffers) {
		if (rid.is_valid() && rd->framebuffer_is_valid(rid)) {
			rd->free_rid(rid);
		}
	}
	const RID rids[] = {
		triangle_index_array, line_index_array, triangle_index_buffer, line_index_buffer,
		ubo, ssam_buffer, cache_color, cache_depth, probe_color, probe_depth, probe_truth_color, probe_truth_depth
	};
	for (const RID &rid : rids) {
		if (rid.is_valid()) {
			rd->free_rid(rid);
		}
	}
	set_ssam = set_warp = set_debug_blit = set_debug_lines = RID();
	cache_framebuffer = warp_framebuffer = probe_framebuffer = probe_truth_framebuffer = RID();
	triangle_index_buffer = triangle_index_array = line_index_buffer = line_index_array = RID();
	ubo = cache_color = cache_depth = ssam_buffer = probe_color = probe_depth = probe_truth_color = probe_truth_depth = RID();
	cache_copy_set = probe_copy_set = RID();
	cache_src_color = cache_src_depth = RID();
	warp_fb_color = warp_fb_depth = RID();
	triangle_index_count = 0;
	line_index_count = 0;
	has_history = false;
}

void FramePredictionEffect::_ensure_size(int p_width, int p_height) {
	RD *rd = RD::get_singleton();
	_free_size_resources();

	int tile_n = params.tile_size;
	int tiles_x = (p_width + tile_n - 1) / tile_n;
	int tiles_y = (p_height + tile_n - 1) / tile_n;
	grid_w = tiles_x + 1;
	grid_h = tiles_y + 1;

	sampler_linear = MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	sampler_nearest = MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);

	Vector<uint8_t> ubo_init;
	ubo_init.resize(sizeof(FrameParams));
	memset(ubo_init.ptrw(), 0, sizeof(FrameParams));
	ubo = rd->uniform_buffer_create(sizeof(FrameParams), ubo_init);

	uint32_t cache_usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	cache_color = _make_texture(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, p_width, p_height, cache_usage);
	cache_depth = _make_texture(RD::DATA_FORMAT_R32_SFLOAT, p_width, p_height, cache_usage);

	Vector<uint8_t> ssam_init;
	ssam_init.resize(grid_w * grid_h * 16);
	memset(ssam_init.ptrw(), 0, ssam_init.size());
	ssam_buffer = rd->storage_buffer_create((uint32_t)ssam_init.size(), ssam_init);

	cache_framebuffer = rd->framebuffer_create(Vector<RID>{ cache_color, cache_depth });

	probe_color = _make_texture(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, p_width, p_height, cache_usage);
	probe_depth = _make_texture(RD::DATA_FORMAT_D32_SFLOAT, p_width, p_height, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
	probe_framebuffer = rd->framebuffer_create(Vector<RID>{ probe_color, probe_depth });
	probe_truth_color = _make_texture(RD::DATA_FORMAT_R16G16B16A16_SFLOAT, p_width, p_height, cache_usage);
	probe_truth_depth = _make_texture(RD::DATA_FORMAT_R32_SFLOAT, p_width, p_height, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
	probe_truth_framebuffer = rd->framebuffer_create(Vector<RID>{ probe_truth_color, probe_truth_depth });

	_create_index_buffers();
	_create_uniform_sets();
	has_history = false;
}

void FramePredictionEffect::_create_index_buffers() {
	RD *rd = RD::get_singleton();
	{
		int count = (grid_w - 1) * (grid_h - 1) * 6;
		Vector<uint8_t> bytes;
		bytes.resize(count * 4);
		uint32_t *w = (uint32_t *)bytes.ptrw();
		int idx = 0;
		for (int y = 0; y < grid_h - 1; y++) {
			for (int x = 0; x < grid_w - 1; x++) {
				uint32_t v00 = (uint32_t)(y * grid_w + x);
				uint32_t v10 = v00 + 1;
				uint32_t v01 = v00 + (uint32_t)grid_w;
				uint32_t v11 = v01 + 1;
				w[idx++] = v00;
				w[idx++] = v10;
				w[idx++] = v11;
				w[idx++] = v00;
				w[idx++] = v11;
				w[idx++] = v01;
			}
		}
		triangle_index_count = (uint32_t)count;
		triangle_index_buffer = rd->index_buffer_create(triangle_index_count, RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(bytes.ptrw(), bytes.size()), false);
		triangle_index_array = rd->index_array_create(triangle_index_buffer, 0, triangle_index_count);
	}
	{
		int count = (grid_w - 1) * grid_h * 2 + grid_w * (grid_h - 1) * 2;
		Vector<uint8_t> bytes;
		bytes.resize(count * 4);
		uint32_t *w = (uint32_t *)bytes.ptrw();
		int idx = 0;
		for (int y = 0; y < grid_h; y++) {
			for (int x = 0; x < grid_w - 1; x++) {
				uint32_t a = (uint32_t)(y * grid_w + x);
				w[idx++] = a;
				w[idx++] = a + 1;
			}
		}
		for (int y = 0; y < grid_h - 1; y++) {
			for (int x = 0; x < grid_w; x++) {
				uint32_t a = (uint32_t)(y * grid_w + x);
				w[idx++] = a;
				w[idx++] = a + (uint32_t)grid_w;
			}
		}
		line_index_count = (uint32_t)count;
		line_index_buffer = rd->index_buffer_create(line_index_count, RD::INDEX_BUFFER_FORMAT_UINT32, Span<uint8_t>(bytes.ptrw(), bytes.size()), false);
		line_index_array = rd->index_array_create(line_index_buffer, 0, line_index_count);
	}
}

void FramePredictionEffect::_create_uniform_sets() {
	RD *rd = RD::get_singleton();
	if (!ubo.is_valid() || !cache_color.is_valid()) {
		return;
	}
	ssam_shader_rid = ssam_shader.version_get_shader(ssam_version, 0);
	{
		Vector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>{ sampler_nearest, cache_depth }));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, ssam_buffer));
		set_ssam = rd->uniform_set_create(uniforms, ssam_shader_rid, 0);
	}
	warp_shader_rid = warp_shader.version_get_shader(warp_version, 0);
	{
		Vector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>{ sampler_linear, cache_color }));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, Vector<RID>{ sampler_nearest, cache_depth }));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, ssam_buffer));
		set_warp = rd->uniform_set_create(uniforms, warp_shader_rid, 0);
	}
	debug_blit_shader_rid = debug_blit_shader.version_get_shader(debug_blit_version, 0);
	{
		Vector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>{ sampler_linear, cache_color }));
		set_debug_blit = rd->uniform_set_create(uniforms, debug_blit_shader_rid, 0);
	}
	debug_lines_shader_rid = debug_lines_shader.version_get_shader(debug_lines_version, 0);
	{
		Vector<RD::Uniform> uniforms;
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, ubo));
		uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, ssam_buffer));
		set_debug_lines = rd->uniform_set_create(uniforms, debug_lines_shader_rid, 0);
	}
}

void FramePredictionEffect::_submit_ssam_and_warp(RID p_framebuffer) {
	RD *rd = RD::get_singleton();
	if (!set_ssam.is_valid() || !set_warp.is_valid() || !p_framebuffer.is_valid()) {
		return;
	}
	{
		RD::ComputeListID compute_list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(compute_list, ssam_pipeline);
		rd->compute_list_bind_uniform_set(compute_list, set_ssam, 0);
		rd->compute_list_dispatch_threads(compute_list, grid_w, grid_h, 1);
		rd->compute_list_end();
	}
	{
		RD::DrawListID draw_list = rd->draw_list_begin(p_framebuffer, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_DEPTH, Vector<Color>{ Color(0, 0, 0, 0) }, 0.0f);
		RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(p_framebuffer);
		rd->draw_list_bind_render_pipeline(draw_list, warp_pipelines[0].get_render_pipeline(RD::INVALID_ID, fb_format));
		rd->draw_list_bind_uniform_set(draw_list, set_warp, 0);
		rd->draw_list_bind_index_array(draw_list, triangle_index_array);
		rd->draw_list_draw(draw_list, true, 1u, 0u);
		rd->draw_list_end();
	}
}

RID FramePredictionEffect::_get_copy_set(RID p_color_texture, RID p_depth_texture, bool p_probe) {
	RD *rd = RD::get_singleton();
	RID &set_ref = p_probe ? probe_copy_set : cache_copy_set;
	RID &col_ref = p_probe ? probe_truth_color : cache_src_color;
	// cache_src_* track the source textures for the last created set; probe sets are rebuilt per use.
	if (!p_probe) {
		if (cache_src_color == p_color_texture && cache_src_depth == p_depth_texture && set_ref.is_valid() && rd->uniform_set_is_valid(set_ref)) {
			return set_ref;
		}
		if (set_ref.is_valid()) {
			if (rd->uniform_set_is_valid(set_ref)) {
				rd->free_rid(set_ref);
			}
			set_ref = RID();
		}
		cache_src_color = p_color_texture;
		cache_src_depth = p_depth_texture;
	} else {
		if (set_ref.is_valid()) {
			if (rd->uniform_set_is_valid(set_ref)) {
				rd->free_rid(set_ref);
			}
			set_ref = RID();
		}
	}
	(void)col_ref;
	RID shader = cache_copy_shader.version_get_shader(cache_copy_version, 0);
	Vector<RD::Uniform> uniforms;
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>{ sampler_nearest, p_color_texture }));
	uniforms.push_back(RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, Vector<RID>{ sampler_nearest, p_depth_texture }));
	set_ref = rd->uniform_set_create(uniforms, shader, 0);
	return set_ref;
}

void FramePredictionEffect::capture_static(RID p_color_texture, RID p_depth_texture) {
	if (!active || !cache_framebuffer.is_valid() || !p_color_texture.is_valid() || !p_depth_texture.is_valid()) {
		return;
	}
	RD *rd = RD::get_singleton();
	RID copy_set = _get_copy_set(p_color_texture, p_depth_texture, false);
	RD::DrawListID dl = rd->draw_list_begin(cache_framebuffer, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_COLOR_1, Vector<Color>{ Color(0, 0, 0, 0), Color(0, 0, 0, 0) }, 1.0f);
	RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(cache_framebuffer);
	rd->draw_list_bind_render_pipeline(dl, cache_copy_pipelines.get_render_pipeline(RD::INVALID_ID, fb_format));
	rd->draw_list_bind_uniform_set(dl, copy_set, 0);
	rd->draw_list_draw(dl, false, 1u, 3u);
	rd->draw_list_end();

	// Cache camera for probe warps on future render frames.
	cache_cam_transform = curr_cam_transform;
	cache_cam_projection = curr_cam_projection;
	cache_taa_jitter = curr_taa_jitter;
}

void FramePredictionEffect::run_prediction(RID p_color_texture, RID p_depth_texture, int p_msaa_mode) {
	if (!active || !prediction_frame || !cache_color.is_valid() || !p_color_texture.is_valid() || !p_depth_texture.is_valid()) {
		return;
	}
	int msaa_idx = CLAMP(p_msaa_mode, 0, MAX_MSAA_MODES - 1);
	last_msaa_mode = msaa_idx;
	RD *rd = RD::get_singleton();
	if (!(warp_fb_color == p_color_texture && warp_fb_depth == p_depth_texture && warp_framebuffer.is_valid() && rd->framebuffer_is_valid(warp_framebuffer))) {
		if (warp_framebuffer.is_valid()) {
			if (rd->framebuffer_is_valid(warp_framebuffer)) {
				rd->free_rid(warp_framebuffer);
			}
			warp_framebuffer = RID();
		}
		warp_framebuffer = rd->framebuffer_create(Vector<RID>{ p_color_texture, p_depth_texture });
		warp_fb_color = p_color_texture;
		warp_fb_depth = p_depth_texture;
	}
	rd->capture_timestamp("FP_SSAM_BEGIN");
	{
		RD::ComputeListID compute_list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(compute_list, ssam_pipeline);
		rd->compute_list_bind_uniform_set(compute_list, set_ssam, 0);
		rd->compute_list_dispatch_threads(compute_list, grid_w, grid_h, 1);
		rd->compute_list_end();
	}
	rd->capture_timestamp("FP_SSAM_END");
	rd->capture_timestamp("FP_WARP_BEGIN");
	{
		RD::DrawListID draw_list = rd->draw_list_begin(warp_framebuffer, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_DEPTH, Vector<Color>{ Color(0, 0, 0, 0) }, 0.0f);
		RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(warp_framebuffer);
		rd->draw_list_bind_render_pipeline(draw_list, warp_pipelines[msaa_idx].get_render_pipeline(RD::INVALID_ID, fb_format));
		rd->draw_list_bind_uniform_set(draw_list, set_warp, 0);
		rd->draw_list_bind_index_array(draw_list, triangle_index_array);
		rd->draw_list_draw(draw_list, true, 1u, 0u);
		rd->draw_list_end();
	}
	rd->capture_timestamp("FP_WARP_END");
}

void FramePredictionEffect::run_probe(RID p_truth_color_texture, RID p_truth_depth_texture) {
	if (!active || prediction_frame || !probe_mode || !cache_color.is_valid() || !probe_framebuffer.is_valid()) {
		return;
	}
	// Export every 20th render frame (even frame_counter); keep the previous cache intact by
	// running the probe BEFORE capture_static overwrites it.
	if ((frame_counter % 20) != 0) {
		return;
	}
	// Rewrite the uniform block with the camera the cache was actually captured with as the
	// "previous" camera, and the current camera as "current".
	_fill_params(cache_cam_transform, cache_cam_projection, cache_taa_jitter, curr_cam_transform, curr_cam_projection, curr_taa_jitter);
	{
		// Copy the current static truth into our own readback-capable RGBA16F texture.
		RD *rd = RD::get_singleton();
		RID truth_set = _get_copy_set(p_truth_color_texture, p_truth_depth_texture, true);
		RD::DrawListID dl = rd->draw_list_begin(probe_truth_framebuffer, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_COLOR_1, Vector<Color>{ Color(0, 0, 0, 0), Color(0, 0, 0, 0) }, 1.0f);
		RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(probe_truth_framebuffer);
		rd->draw_list_bind_render_pipeline(dl, cache_copy_pipelines.get_render_pipeline(RD::INVALID_ID, fb_format));
		rd->draw_list_bind_uniform_set(dl, truth_set, 0);
		rd->draw_list_draw(dl, false, 1u, 3u);
		rd->draw_list_end();
	}
	_submit_ssam_and_warp(probe_framebuffer);
	_export_probe_pair(probe_truth_color);
	probe_pair_counter++;
}

void FramePredictionEffect::_export_probe_pair(RID p_truth_color_texture) {
	RD *rd = RD::get_singleton();
	if (!probe_color.is_valid() || !p_truth_color_texture.is_valid()) {
		return;
	}
	RD::TextureFormat truth_format = rd->texture_get_format(p_truth_color_texture);
	if (truth_format.format != RD::DATA_FORMAT_R16G16B16A16_SFLOAT) {
		if (!probe_format_warned) {
			probe_format_warned = true;
			WARN_PRINT("FramePrediction probe: unsupported engine color format " + itos((int)truth_format.format) + ", probe export disabled.");
		}
		return;
	}
	Vector<uint8_t> pred_raw = rd->texture_get_data(probe_color, 0);
	Vector<uint8_t> truth_raw = rd->texture_get_data(p_truth_color_texture, 0);
	if (pred_raw.size() < (int)(width * height * 8) || truth_raw.size() < (int)(width * height * 8)) {
		if (!probe_format_warned) {
			probe_format_warned = true;
			WARN_PRINT("FramePrediction probe: readback too small pred=" + itos(pred_raw.size()) + " truth=" + itos(truth_raw.size()) + " expected=" + itos(width * height * 8));
		}
		return;
	}
	String dir = ProjectSettings::get_singleton()->globalize_path("user://frame_prediction_probe");
	DirAccess::make_dir_recursive_absolute(dir);
	Vector<uint8_t> pred_rgba8;
	Vector<uint8_t> truth_rgba8;
	pred_rgba8.resize(width * height * 4);
	truth_rgba8.resize(width * height * 4);
	const uint16_t *pred16 = (const uint16_t *)pred_raw.ptr();
	const uint16_t *truth16 = (const uint16_t *)truth_raw.ptr();
	for (int i = 0; i < width * height; i++) {
		for (int c = 0; c < 3; c++) {
			float pv = _half_to_float(pred16[i * 4 + c]);
			float tv = _half_to_float(truth16[i * 4 + c]);
			pred_rgba8.write[i * 4 + c] = _float_to_srgb8(pv);
			truth_rgba8.write[i * 4 + c] = _float_to_srgb8(tv);
		}
		pred_rgba8.write[i * 4 + 3] = 255;
		truth_rgba8.write[i * 4 + 3] = 255;
	}
	String base = dir + "/pair_" + itos(probe_pair_counter);
	{
		Ref<FileAccess> f = FileAccess::open(base + "_pred.raw", FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_buffer(pred_rgba8.ptr(), pred_rgba8.size());
		}
	}
	{
		Ref<FileAccess> f = FileAccess::open(base + "_truth.raw", FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_buffer(truth_rgba8.ptr(), truth_rgba8.size());
		}
	}
	{
		Ref<FileAccess> f = FileAccess::open(base + "_meta.txt", FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_line("width=" + itos(width));
			f->store_line("height=" + itos(height));
			f->store_line("tile=" + itos(params.tile_size));
			f->store_line("filter=" + itos(params.filter_mode));
			f->store_line("frame=" + itos(frame_counter));
		}
	}
}

void FramePredictionEffect::run_debug_overlay(RID p_color_texture, RID p_depth_texture, int p_msaa_mode) {
	(void)p_depth_texture;
	int mode = params.debug_mode;
	if (!active || (mode != 1 && mode != 2) || !p_color_texture.is_valid()) {
		return;
	}
	int msaa_idx = CLAMP(p_msaa_mode, 0, MAX_MSAA_MODES - 1);
	RD *rd = RD::get_singleton();
	RID fb = rd->framebuffer_create(Vector<RID>{ p_color_texture });
	RD::FramebufferFormatID fb_format = rd->framebuffer_get_format(fb);
	if (mode == 1 && set_debug_blit.is_valid()) {
		RD::DrawListID dl = rd->draw_list_begin(fb);
		rd->draw_list_bind_render_pipeline(dl, debug_blit_pipelines[msaa_idx].get_render_pipeline(RD::INVALID_ID, fb_format));
		rd->draw_list_bind_uniform_set(dl, set_debug_blit, 0);
		rd->draw_list_draw(dl, false, 1u, 3u);
		rd->draw_list_end();
	} else if (mode == 2 && set_debug_lines.is_valid() && line_index_array.is_valid()) {
		RD::DrawListID dl = rd->draw_list_begin(fb);
		rd->draw_list_bind_render_pipeline(dl, debug_lines_pipelines[msaa_idx].get_render_pipeline(RD::INVALID_ID, fb_format));
		rd->draw_list_bind_uniform_set(dl, set_debug_lines, 0);
		rd->draw_list_bind_index_array(dl, line_index_array);
		rd->draw_list_draw(dl, true, 1u, 0u);
		rd->draw_list_end();
	}
	rd->free_rid(fb);
}

void FramePredictionEffect::_update_gpu_timestamps() {
	RD *rd = RD::get_singleton();
	gpu_valid = false;
	uint32_t count = rd->get_captured_timestamps_count();
	if (count == 0) {
		return;
	}
	uint64_t begin_ssam = 0, end_ssam = 0, begin_warp = 0, end_warp = 0;
	for (uint32_t i = 0; i < count; i++) {
		String name = rd->get_captured_timestamp_name(i);
		uint64_t t = rd->get_captured_timestamp_gpu_time(i);
		if (name == "FP_SSAM_BEGIN") {
			begin_ssam = t;
		} else if (name == "FP_SSAM_END") {
			end_ssam = t;
		} else if (name == "FP_WARP_BEGIN") {
			begin_warp = t;
		} else if (name == "FP_WARP_END") {
			end_warp = t;
		}
	}
	if (end_ssam > begin_ssam && begin_ssam > 0) {
		gpu_ssam_ms = (float)((double)(end_ssam - begin_ssam) / 1000000.0);
		gpu_valid = true;
	}
	if (end_warp > begin_warp && begin_warp > 0) {
		gpu_warp_ms = (float)((double)(end_warp - begin_warp) / 1000000.0);
		gpu_valid = true;
	}
}

void FramePredictionEffect::_publish_debug() {
	if (!params.publish_stats) {
		return;
	}
	String dst_path = _fp_user_file("frame_prediction_stats.txt");
	Ref<FileAccess> f = FileAccess::open(dst_path, FileAccess::WRITE);
	if (f.is_valid()) {
		f->store_line("prediction=" + String(prediction_frame ? "1" : "0"));
		f->store_line("static_elements=" + itos(last_static_elements));
		f->store_line("shadow_pass=" + String(last_shadow_pass ? "1" : "0"));
		f->store_line("fallback_count=" + itos(fallback_count));
		f->store_line("gpu_valid=" + String(gpu_valid ? "1" : "0"));
		f->store_line("gpu_ssam_ms=" + String::num(gpu_ssam_ms, 4));
		f->store_line("gpu_warp_ms=" + String::num(gpu_warp_ms, 4));
		f->store_line("msaa_mode=" + itos(last_msaa_mode));
		f->store_line("frame=" + itos(frame_counter));
		f->store_line("pid=" + itos(OS::get_singleton()->get_process_id()));
	}
}

void FramePredictionEffect::end_frame(int p_static_elements_drawn, bool p_shadow_pass_ran) {
	if (!active) {
		return;
	}
	last_static_elements = p_static_elements_drawn;
	last_shadow_pass = p_shadow_pass_ran;
	_publish_debug();

	uint64_t now_usec = OS::get_singleton()->get_ticks_usec();
	if (last_frame_end_usec > 0 && now_usec > last_frame_end_usec) {
		double elapsed_usec = (double)(now_usec - last_frame_end_usec);
		if (!prediction_frame) {
			ema_render_frame_usec = (ema_render_frame_usec <= 0.0) ? elapsed_usec : (ema_render_frame_usec * 0.8 + elapsed_usec * 0.2);
		} else if (params.frame_pacing_enabled) {
			double target_usec = 0.0;
			if (params.frame_pacing_target_hz > 1.0f) {
				target_usec = 1000000.0 / (double)params.frame_pacing_target_hz;
			} else if (ema_render_frame_usec > 0.0) {
				// Gentle odd/even pacing cap (<= 1.5ms) to smooth sawtooth jitter without sacrificing VSync-OFF throughput.
				target_usec = MIN(ema_render_frame_usec * 0.5, elapsed_usec + 1500.0);
			}
			if (target_usec > elapsed_usec + 250.0) {
				uint32_t wait_usec = (uint32_t)MIN(target_usec - elapsed_usec, 8000.0);
				OS::get_singleton()->delay_usec(wait_usec);
				now_usec = OS::get_singleton()->get_ticks_usec();
			}
		}
	}
	last_frame_end_usec = now_usec;
	frame_counter++;
}
