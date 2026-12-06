// [library:3d] GXM shader sources and loading (see gxm_shaders.h).

#include "gxm_shaders.h"

#include "miniwin.h"

#include <SDL3/SDL.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/shacccg.h>
#include <string.h>

// --- Cg sources ---
//
// The game submits Direct3D 6 pre-transformed vertices (D3DTLVERTEX): screen-space x/y,
// a depth in [0,1], rhw = 1/w, two packed D3DCOLORs and one UV pair. The vertex program
// only rebuilds clip space from those so the hardware perspective-corrects colors and UVs
// the way Direct3D did. Colors arrive as U8N4 attributes in memory byte order (B, G, R, A)
// and are swizzled back to RGBA here. Varyings use TEXCOORD semantics for full-precision
// interpolation.
static const char* g_tlVertexSource = R"CG(
void main(
	float4 aPos : POSITION,
	float4 aColor : COLOR0,
	float4 aSpecular : COLOR1,
	float2 aUV : TEXCOORD0,
	uniform float2 uViewport,
	out float4 vPosition : POSITION,
	out float2 vUV : TEXCOORD0,
	out float4 vColor : TEXCOORD1,
	out float4 vSpecular : TEXCOORD2
)
{
	float w = 1.0f / aPos.w;
	float x = (aPos.x * 2.0f / uViewport.x - 1.0f) * w;
	float y = (1.0f - aPos.y * 2.0f / uViewport.y) * w;
	float z = (aPos.z * 2.0f - 1.0f) * w;
	vPosition = float4(x, y, z, w);
	vColor = aColor.bgra;
	vSpecular = aSpecular.bgra;
	vUV = aUV;
}
)CG";

// Fragment program. Compiled twice: TEXTURED=0 (no sampler) and TEXTURED=1. The per-draw
// render state that the GL backends pass as integer uniforms is packed into two float
// vectors here: uOps = (colorOp, alphaOp, specular, colorKey), uAlphaTest = (func, ref)
// with func 0 = disabled, otherwise the D3DCMPFUNC value (1 = never ... 8 = always).
static const char* g_tlFragmentSource = R"CG(
void main(
	float2 vUV : TEXCOORD0,
	float4 vColor : TEXCOORD1,
	float4 vSpecular : TEXCOORD2,
	uniform float4 uOps,
	uniform float2 uAlphaTest,
#if TEXTURED
	uniform sampler2D uTexture,
#endif
	out float4 outColor : COLOR
)
{
	float4 sampled = float4(1.0f, 1.0f, 1.0f, 1.0f);
#if TEXTURED
	sampled = tex2D(uTexture, vUV);
	if (uOps.w > 0.5f && sampled.a < 0.5f) {
		discard;
	}
#endif

	float4 color;
	if (uOps.x < 0.5f) {
		color.rgb = vColor.rgb * sampled.rgb;
	}
	else if (uOps.x < 1.5f) {
		color.rgb = sampled.rgb;
	}
	else {
		color.rgb = vColor.rgb;
	}
	if (uOps.y < 0.5f) {
		color.a = vColor.a * sampled.a;
	}
	else if (uOps.y < 1.5f) {
		color.a = sampled.a;
	}
	else {
		color.a = vColor.a;
	}

	if (uOps.z > 0.5f) {
		color.rgb += vSpecular.rgb;
	}

	float func = uAlphaTest.x;
	if (func > 0.5f) {
		float a = color.a;
		float r = uAlphaTest.y;
		bool keep = true; // "pass" is a reserved word in Cg
		if (func < 1.5f) {
			keep = false;
		}
		else if (func < 2.5f) {
			keep = a < r;
		}
		else if (func < 3.5f) {
			keep = a == r;
		}
		else if (func < 4.5f) {
			keep = a <= r;
		}
		else if (func < 5.5f) {
			keep = a > r;
		}
		else if (func < 6.5f) {
			keep = a != r;
		}
		else if (func < 7.5f) {
			keep = a >= r;
		}
		if (!keep) {
			discard;
		}
	}

	outColor = color;
}
)CG";

struct ShaderSpec {
	const char* m_name;
	const char* m_source;
	bool m_fragment;
	const char* m_define; // "NAME=VALUE" or nullptr
};

static const ShaderSpec g_specs[MINIWIN_GXM_SHADER_COUNT] = {
	{"tl.vert", nullptr, false, nullptr},
	{"tl.color.frag", nullptr, true, "TEXTURED=0"},
	{"tl.texture.frag", nullptr, true, "TEXTURED=1"},
};

static const char* ShaderSource(MiniwinGxmShader p_shader)
{
	return p_shader == MINIWIN_GXM_SHADER_TL_VERTEX ? g_tlVertexSource : g_tlFragmentSource;
}

static void* g_programs[MINIWIN_GXM_SHADER_COUNT];
static bool g_failed[MINIWIN_GXM_SHADER_COUNT]; // compile errors are final for the process

static const char* c_cacheDir = "ux0:data/racers/shaders";

static void CachePath(const ShaderSpec& p_spec, char* p_path, size_t p_size)
{
	SDL_snprintf(p_path, p_size, "%s/%s.gxp", c_cacheDir, p_spec.m_name);
}

// --- Runtime compilation through the firmware's Cg compiler ---

static SceUID g_compilerModule = -1;
static bool g_compilerTried;
static SceShaccCgSourceFile g_compilerInput;

static SceShaccCgSourceFile* OpenSourceCallback(
	const char* p_fileName,
	const SceShaccCgSourceLocation* p_includedFrom,
	const SceShaccCgCompileOptions* p_options,
	const char** p_errorString
)
{
	(void) p_fileName;
	(void) p_includedFrom;
	(void) p_options;
	(void) p_errorString;
	return &g_compilerInput;
}

static void* CompilerMalloc(unsigned int p_size)
{
	return SDL_malloc(p_size);
}

static void CompilerFree(void* p_mem)
{
	SDL_free(p_mem);
}

static bool CompilerAvailable()
{
	if (g_compilerTried) {
		return g_compilerModule >= 0;
	}
	g_compilerTried = true;

	static const char* c_paths[] = {
		"ur0:data/libshacccg.suprx",
		"ur0:data/external/libshacccg.suprx",
		"vs0:sys/external/libshacccg.suprx",
	};
	for (const char* path : c_paths) {
		SceUID module = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr);
		if (module >= 0) {
			g_compilerModule = module;
			// The module has no allocator of its own: compiling without this call jumps
			// through a null function pointer on the first allocation.
			sceShaccCgSetDefaultAllocator(CompilerMalloc, CompilerFree);
			SDL_LogInfo(LOG_CATEGORY_MINIWIN, "GXM: Cg compiler loaded from %s", path);
			return true;
		}
	}
	SDL_LogError(
		LOG_CATEGORY_MINIWIN,
		"GXM: libshacccg.suprx not found (ur0:data/libshacccg.suprx); cannot compile shaders on this device"
	);
	return false;
}

static void* CompileShader(const ShaderSpec& p_spec, const char* p_source, size_t* p_size)
{
	if (!CompilerAvailable()) {
		return nullptr;
	}

	g_compilerInput.fileName = p_spec.m_name;
	g_compilerInput.text = p_source;
	g_compilerInput.size = (SceUInt32) strlen(p_source);

	SceShaccCgCompileOptions options;
	memset(&options, 0, sizeof(options));
	sceShaccCgInitializeCompileOptions(&options);
	options.mainSourceFile = p_spec.m_name;
	options.targetProfile = p_spec.m_fragment ? SCE_SHACCCG_PROFILE_FP : SCE_SHACCCG_PROFILE_VP;
	options.entryFunctionName = "main";
	const char* defines[1] = {p_spec.m_define};
	options.macroDefinitionCount = p_spec.m_define ? 1 : 0;
	options.macroDefinitions = p_spec.m_define ? defines : nullptr;
	options.useFx = 1;
	options.optimizationLevel = 3;
	options.useFastmath = 1;
	options.useFastprecision = 0;
	options.useFastint = 0;
	options.warningLevel = 1;

	SceShaccCgCallbackList callbacks;
	memset(&callbacks, 0, sizeof(callbacks));
	sceShaccCgInitializeCallbackList(&callbacks, SCE_SHACCCG_TRIVIAL);
	callbacks.openFile = OpenSourceCallback;

	const SceShaccCgCompileOutput* output = sceShaccCgCompileProgram(&options, &callbacks, 0);
	if (!output) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: sceShaccCgCompileProgram returned nothing for %s", p_spec.m_name);
		return nullptr;
	}

	for (SceInt32 i = 0; i < output->diagnosticCount; i++) {
		const SceShaccCgDiagnosticMessage& diag = output->diagnostics[i];
		int line = diag.location ? (int) diag.location->lineNumber : -1;
		if (diag.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: %s:%d: error: %s", p_spec.m_name, line, diag.message);
		}
		else {
			SDL_LogWarn(LOG_CATEGORY_MINIWIN, "GXM: %s:%d: %s", p_spec.m_name, line, diag.message);
		}
	}

	void* program = nullptr;
	if (output->programData && output->programSize) {
		program = SDL_malloc(output->programSize);
		memcpy(program, output->programData, output->programSize);
		*p_size = output->programSize;
	}
	sceShaccCgDestroyCompileOutput(output);
	return program;
}

static void* LoadPrebuilt(const ShaderSpec& p_spec, size_t* p_size)
{
	// Shipped in the VPK (see the Vita packaging block in the top-level CMakeLists.txt).
	char path[256];
	SDL_snprintf(path, sizeof(path), "app0:shaders/%s.gxp", p_spec.m_name);
	void* data = SDL_LoadFile(path, p_size);
	if (data && sceGxmProgramCheck((const SceGxmProgram*) data) < 0) {
		SDL_free(data);
		data = nullptr;
	}
	return data;
}

static void* LoadCached(const ShaderSpec& p_spec, size_t* p_size)
{
	char path[256];
	CachePath(p_spec, path, sizeof(path));
	void* data = SDL_LoadFile(path, p_size);
	if (!data) {
		return nullptr;
	}
	if (sceGxmProgramCheck((const SceGxmProgram*) data) < 0) {
		SDL_LogWarn(LOG_CATEGORY_MINIWIN, "GXM: cached shader %s is invalid; recompiling", path);
		SDL_free(data);
		return nullptr;
	}
	return data;
}

static void StoreCached(const ShaderSpec& p_spec, const void* p_data, size_t p_size)
{
	SDL_CreateDirectory(c_cacheDir);
	char path[256];
	CachePath(p_spec, path, sizeof(path));
	if (!SDL_SaveFile(path, p_data, p_size)) {
		SDL_LogWarn(LOG_CATEGORY_MINIWIN, "GXM: could not cache shader %s: %s", path, SDL_GetError());
	}
}

const SceGxmProgram* MiniwinGxm_GetShader(MiniwinGxmShader p_shader)
{
	if (p_shader < 0 || p_shader >= MINIWIN_GXM_SHADER_COUNT) {
		return nullptr;
	}
	if (g_programs[p_shader]) {
		return (const SceGxmProgram*) g_programs[p_shader];
	}
	if (g_failed[p_shader]) {
		return nullptr;
	}

	const ShaderSpec& spec = g_specs[p_shader];
	size_t size = 0;
	void* program = LoadPrebuilt(spec, &size);
	if (program) {
		SDL_LogInfo(LOG_CATEGORY_MINIWIN, "GXM: shader %s loaded from app0 (%u bytes)", spec.m_name, (unsigned) size);
	}
	else if ((program = LoadCached(spec, &size)) != nullptr) {
		SDL_LogInfo(LOG_CATEGORY_MINIWIN, "GXM: shader %s loaded from cache (%u bytes)", spec.m_name, (unsigned) size);
	}
	else {
		program = CompileShader(spec, ShaderSource(p_shader), &size);
		if (!program) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: shader %s unavailable", spec.m_name);
			g_failed[p_shader] = true;
			return nullptr;
		}
		if (sceGxmProgramCheck((const SceGxmProgram*) program) < 0) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: compiled shader %s failed sceGxmProgramCheck", spec.m_name);
			SDL_free(program);
			g_failed[p_shader] = true;
			return nullptr;
		}
		SDL_LogInfo(LOG_CATEGORY_MINIWIN, "GXM: shader %s compiled on device (%u bytes)", spec.m_name, (unsigned) size);
		StoreCached(spec, program, size);
	}

	g_programs[p_shader] = program;
	return (const SceGxmProgram*) program;
}

void MiniwinGxm_ReleaseShaders()
{
	for (int i = 0; i < MINIWIN_GXM_SHADER_COUNT; i++) {
		SDL_free(g_programs[i]);
		g_programs[i] = nullptr;
	}
	if (g_compilerModule >= 0) {
		sceShaccCgReleaseCompiler();
		sceKernelStopUnloadModule(g_compilerModule, 0, nullptr, 0, nullptr, nullptr);
		g_compilerModule = -1;
	}
	g_compilerTried = false;
	memset(g_failed, 0, sizeof(g_failed));
}
