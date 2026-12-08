// [library:3d] GXM shader programs (see gxm_shaders.h).

#include "gxm_shaders.h"

#include "miniwin.h"

#include <SDL3/SDL.h>

// Embedded by shaders/gxm_shaders.s from the tracked .gxp files.
extern "C"
{
	extern const uint8_t _inc_tlVertexGxp[];
	extern const uint8_t _inc_tlColorFragmentGxp[];
	extern const uint8_t _inc_tlTextureFragmentGxp[];
}

struct ShaderEntry {
	const char* m_name;
	const uint8_t* m_data;
};

// The vertex program rebuilds clip space from the game's pre-transformed D3DTLVERTEX
// data; the fragment program is one source compiled with TEXTURED=0 and TEXTURED=1
// (shaders/tl.frag.cg explains the packed render-state uniforms).
static const ShaderEntry g_entries[MINIWIN_GXM_SHADER_COUNT] = {
	{"tl.vert", _inc_tlVertexGxp},
	{"tl.color.frag", _inc_tlColorFragmentGxp},
	{"tl.texture.frag", _inc_tlTextureFragmentGxp},
};

static int g_checked[MINIWIN_GXM_SHADER_COUNT]; // 0 not yet, 1 valid, -1 rejected

const SceGxmProgram* MiniwinGxm_GetShader(MiniwinGxmShader p_shader)
{
	if (p_shader < 0 || p_shader >= MINIWIN_GXM_SHADER_COUNT) {
		return nullptr;
	}
	const ShaderEntry& entry = g_entries[p_shader];
	const SceGxmProgram* program = (const SceGxmProgram*) entry.m_data;
	if (!g_checked[p_shader]) {
		if (sceGxmProgramCheck(program) < 0) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: embedded shader %s failed sceGxmProgramCheck", entry.m_name);
			g_checked[p_shader] = -1;
		}
		else {
			g_checked[p_shader] = 1;
		}
	}
	return g_checked[p_shader] > 0 ? program : nullptr;
}
