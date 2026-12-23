// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-30: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
// Changes: Copyright 2026 tyrannotorus
#version 450
// Deadcast: the polygons' vertex shader, compiled to SPIR-V by the build once for each pp_Gouraud (0, 1)
// and DIV_POS_Z (0, 1), and once more for each pp_Gouraud with DIV_POS_Z 0 and VDEPTH (vulkan_context.h VertexDepth)
#if pp_Gouraud == 0
#define INTERPOLATION flat
#else
#define INTERPOLATION
#endif

layout (std140, set = 0, binding = 0) uniform VertexShaderUniforms
{
	mat4 ndcMat;
} uniformBuffer;

layout (location = 0) in vec4         in_pos;
layout (location = 1) in vec4        in_base;
layout (location = 2) in vec4        in_offs;
layout (location = 3) in mediump vec2 in_uv;

layout (location = 0) INTERPOLATION out highp vec4 vtx_base;
layout (location = 1) INTERPOLATION out highp vec4 vtx_offs;
layout (location = 2) out highp vec3 vtx_uv;
// Deadcast: computed alike in every pipeline, so a second pass meets the first's coverage and depth exactly
invariant gl_Position;
invariant vtx_uv;

void main()
{
	vec4 vpos = uniformBuffer.ndcMat * in_pos;
#if DIV_POS_Z == 1
	vpos /= vpos.z;
	vpos.z = vpos.w;
#endif
	vtx_base = in_base;
	vtx_offs = in_offs;
	vtx_uv = vec3(in_uv, vpos.z);
#if pp_Gouraud == 1 && DIV_POS_Z != 1
	vtx_base *= vpos.z;
	vtx_offs *= vpos.z;
#endif

#if DIV_POS_Z != 1
	vtx_uv.xy *= vpos.z;
	vpos.w = 1.0;
#ifdef VDEPTH
	// the depth: 1/W, linear in screen space, so the rasterizer interpolates it exactly; times VDEPTH, the scale
	// that puts 1/W = 1e-5 * (2^34 - 1) at 1, where poly.frag's log2 depth reached 1 (clamped above it, as there)
	vpos.z *= VDEPTH;
#else
	vpos.z = 0.0;	// the depth is poly.frag's
#endif
#endif
	gl_Position = vpos;
}
