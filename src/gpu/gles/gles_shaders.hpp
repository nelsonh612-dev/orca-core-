// Orca Core — shader sources of the OpenGL ES backend (see shaders.cpp).
#pragma once

#include <string>

namespace orca::gpu::gles {
extern const char* kVertexShader;
extern const char* kVertexShaderFast;
extern const char* kVertexShaderHw;
extern const char* kFragmentShader;
// The fragment shader of one pipeline configuration (fragment_gen.cpp): `regs` holds,
// by BP register number, the structural bits (Backend's kSpecMasks) of that
// configuration; the other registers stay uniforms. Same pixels as kFragmentShader.
std::string specialized_fragment_shader(const unsigned int* regs);
} // namespace orca::gpu::gles
