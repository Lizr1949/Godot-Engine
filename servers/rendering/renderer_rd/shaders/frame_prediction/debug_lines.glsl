#[vertex]

#version 450

#VERSION_DEFINES

// Debug F6 mode 2: SSAM wireframe overlay. Same vertex source as warp.glsl, line primitive.

layout(location = 0) out vec2 v_uv;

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
	vec4 v = vertices[gl_VertexIndex];
	v_uv = v.zw;
	gl_Position = vec4(v.xy, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 frag_color;

void main() {
	frag_color = vec4(1.0, 0.82, 0.25, 1.0);
}
