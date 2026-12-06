#pragma once

// [library:3d] Shader programs for the GXM backend. The Cg sources live in
// gxm_shaders.cpp; a program is obtained, in order of preference, from a .gxp cached on
// the memory card (ux0:data/racers/shaders/<name>.gxp), or by compiling the source on the
// device with the firmware's Cg compiler (libshacccg.suprx), after which the result is
// written to that cache so the compiler is only needed once.

#include <psp2/gxm.h>

enum MiniwinGxmShader {
	MINIWIN_GXM_SHADER_TL_VERTEX = 0,
	MINIWIN_GXM_SHADER_TL_FRAGMENT_COLOR = 1,
	MINIWIN_GXM_SHADER_TL_FRAGMENT_TEXTURE = 2,
	MINIWIN_GXM_SHADER_COUNT = 3,
};

// Returns the program (owned by this module; valid until MiniwinGxm_ReleaseShaders) or
// nullptr with the reason logged.
const SceGxmProgram* MiniwinGxm_GetShader(MiniwinGxmShader p_shader);
void MiniwinGxm_ReleaseShaders();
