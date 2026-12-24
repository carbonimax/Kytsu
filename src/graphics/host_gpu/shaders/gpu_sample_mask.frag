#version 450 core

// The fragment shader of a draw that has none while PA_SC_AA_MASK excludes samples.
// Constants: PixelSampleMask in ShaderIR.h, 16 bits per pixel of the 2x2 quad.
layout(constant_id = 0) const uint excluded_row0 = 0u;
layout(constant_id = 1) const uint excluded_row1 = 0u;

void main() {
	uvec2 pixel      = uvec2(gl_FragCoord.xy) & 1u;
	uint  excluded   = pixel.y != 0u ? excluded_row1 : excluded_row0;
	gl_SampleMask[0] = int(~(excluded >> (pixel.x * 16u)));
}
