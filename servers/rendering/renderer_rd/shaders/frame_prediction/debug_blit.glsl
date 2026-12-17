#[vertex]

#version 450

#VERSION_DEFINES

// Debug view blit (F6 mode 1): fullscreen triangle.

layout(location = 0) out vec2 uv_interp;

void main() {
	vec2 pos = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
	uv_interp = pos;
	gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

// Debug F6 mode 1: preview the cached static color buffer (diagnostic only).

layout(location = 0) in vec2 uv_interp;
layout(location = 0) out vec4 frag_color;

layout(set = 0, binding = 1) uniform sampler2D cached_color;

void main() {
	frag_color = texture(cached_color, uv_interp);
}
