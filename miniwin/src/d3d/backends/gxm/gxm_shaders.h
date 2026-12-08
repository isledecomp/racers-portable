#pragma once

// [library:3d] Shader programs for the GXM backend. The Cg sources are the .cg files in
// shaders/, tracked next to the .gxp binaries they compile to (shaders/CMakeLists.txt
// recompiles them when psp2cgc is available); the binaries are embedded into the
// executable, so nothing is compiled or cached on the device.

#include <psp2/gxm.h>

enum MiniwinGxmShader {
	MINIWIN_GXM_SHADER_TL_VERTEX = 0,
	MINIWIN_GXM_SHADER_TL_FRAGMENT_COLOR = 1,
	MINIWIN_GXM_SHADER_TL_FRAGMENT_TEXTURE = 2,
	MINIWIN_GXM_SHADER_COUNT = 3,
};

// Returns the embedded program, or nullptr with the reason logged if it fails
// sceGxmProgramCheck.
const SceGxmProgram* MiniwinGxm_GetShader(MiniwinGxmShader p_shader);
