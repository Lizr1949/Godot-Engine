#[vertex]

#version 450

#VERSION_DEFINES

// Pass 0: copy the clean static SceneColor / SceneDepth into the persistent caches.
// Fullscreen triangle generated procedurally from gl_VertexIndex.

layout(location = 0) out vec2 uv_interp;

void main() {
	vec2 pos = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
	uv_interp = pos;
	gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

// Outputs: location 0 = RGBA16F cached color, location 1 = R32Sfloat cached Reverse-Z depth.

layout(location = 0) in vec2 uv_interp;
layout(location = 0) out vec4 out_color;
layout(location = 1) out float out_depth;

layout(set = 0, binding = 1) uniform sampler2D source_color;
layout(set = 0, binding = 2) uniform sampler2D source_depth;

void main() {
	vec4 color = texture(source_color, uv_interp);
	if (any(isnan(color)) || any(isinf(color))) {
		color = vec4(0.0, 0.0, 0.0, 1.0);
	}
	float depth = texture(source_depth, uv_interp).r;
	if (isnan(depth) || isinf(depth)) {
		depth = 0.0;
	}
	out_color = color;
	out_depth = clamp(depth, 0.0, 1.0);
}
