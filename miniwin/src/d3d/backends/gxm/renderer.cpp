// [library:3d] PlayStation Vita GXM render backend. Same D3DTLVERTEX rasterizer contract as
// the GL backends, built directly on Sony's GXM API: the scene is rendered into a persistent
// offscreen color surface (DirectDraw's backbuffer keeps its contents across flips) and
// composited into one of three display buffers at Present, letterboxed, with the touch
// overlay on top. Geometry is streamed into per-frame ring buffers; three frames are kept
// in flight and GPU notifications gate the reuse of a frame's buffers and the overwrite of
// textures it sampled. Context and display plumbing follows isle-portable's GXM backend.

#include "backends.h"
#include "gxm_memory.h"
#include "gxm_shaders.h"
#include "miniwin.h"
#include "overlay.h"
#include "renderbackend.h"

#include <miniwin/miniwinapp.h>
#include <psp2/common_dialog.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#define GXM_DISPLAY_WIDTH 960
#define GXM_DISPLAY_HEIGHT 544
#define GXM_DISPLAY_STRIDE 1024
#define GXM_DISPLAY_BUFFERS 3
#define GXM_PENDING_SWAPS 2
#define GXM_FRAME_SLOTS 3
#define GXM_VERTEX_RING_BYTES (2 * 1024 * 1024)
#define GXM_INDEX_RING_BYTES (512 * 1024)
#define GXM_CDRAM_POOL_BYTES (64 * 1024 * 1024)
#define GXM_MAX_SEQUENTIAL_VERTICES 65536

#define GXM_ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

struct GxmDisplayData {
	void* m_address;
};

struct GxmTexture {
	void* m_data = nullptr;
	SceGxmTexture m_texture;
	int m_width = 0;
	int m_height = 0;
	size_t m_size = 0;
	Uint64 m_lastUsedFrame = 0;
	bool m_used = false;  // sampled by at least one submitted draw
	bool m_alive = false; // slot in use
};

struct GxmFrameSlot {
	SceUID m_ringUid = -1;
	Uint8* m_vertexRing = nullptr;
	Uint8* m_indexRing = nullptr;
	size_t m_vertexUsed = 0;
	size_t m_indexUsed = 0;
	SceGxmNotification m_notification;
	Uint32 m_notificationBase = 0; // the region's value before this slot's first frame
	Uint64 m_frame = 0;
	bool m_hasFrame = false;
	std::vector<void*> m_deferredFree;
};

struct GxmFragmentVariant {
	const SceGxmProgram* m_gxp = nullptr;
	SceGxmShaderPatcherId m_id = nullptr;
	const SceGxmProgramParameter* m_uOps = nullptr;
	const SceGxmProgramParameter* m_uAlphaTest = nullptr;
	unsigned int m_textureUnit = 0;
};

struct GxmPatchedFragment {
	Uint32 m_key;
	SceGxmFragmentProgram* m_program;
};

class MiniwinGxmBackend : public MiniwinRenderBackend {
public:
	~MiniwinGxmBackend() override;

	bool Init(SDL_Window* p_window) override;
	void Resize(int p_width, int p_height) override;
	Uint32 CreateTexture(int p_width, int p_height, const void* p_rgba, bool p_mipmaps) override;
	void UpdateTexture(Uint32 p_id, int p_width, int p_height, const void* p_rgba, bool p_mipmaps) override;
	void DestroyTexture(Uint32 p_id) override;
	void BeginScene() override;
	void Clear(const SDL_Rect* p_rect, float p_r, float p_g, float p_b, bool p_color, bool p_depth) override;
	void DrawTriangles(
		const MiniwinRasterState& p_state,
		const D3DTLVERTEX* p_vertices,
		Uint32 p_vertexCount,
		const Uint16* p_indices,
		Uint32 p_indexCount
	) override;
	void EndScene() override;
	void Present() override;
	void DrawOverlay(
		const D3DTLVERTEX* p_vertices,
		Uint32 p_vertexCount,
		const Uint16* p_indices,
		Uint32 p_indexCount
	) override;
	SDL_Surface* ReadBackbuffer() override;

private:
	bool InitContext();
	bool InitDisplay();
	bool InitShaders();
	bool InitFrameSlots();
	bool EnsureSceneTarget(int p_width, int p_height);
	void DestroySceneTarget();
	void UpdateViewport();

	void EnsureSceneBegun();
	void EndActiveScene(const SceGxmNotification* p_notification);
	void DrawInternal(
		const MiniwinRasterState& p_state,
		bool p_colorWrite,
		float p_viewportW,
		float p_viewportH,
		const D3DTLVERTEX* p_vertices,
		Uint32 p_vertexCount,
		const Uint16* p_indices,
		Uint32 p_indexCount
	);
	void DrawClearQuad(
		float p_x0,
		float p_y0,
		float p_x1,
		float p_y1,
		float p_r,
		float p_g,
		float p_b,
		bool p_color,
		bool p_depth,
		float p_viewportW,
		float p_viewportH
	);
	SceGxmFragmentProgram* GetFragmentProgram(const MiniwinRasterState& p_state, bool p_textured, bool p_colorWrite);

	GxmTexture* LookupTexture(Uint32 p_id);
	bool AllocateTextureStorage(GxmTexture& p_texture, int p_width, int p_height);
	void FillTexture(GxmTexture& p_texture, const void* p_rgba);
	bool FrameDone(Uint64 p_frame) const;
	void DeferFree(void* p_ptr, Uint64 p_frame);
	GxmFrameSlot& CurrentSlot() { return m_slots[m_frame % GXM_FRAME_SLOTS]; }

	static SceGxmDepthFunc DepthFunc(D3DCMPFUNC p_func);
	static SceGxmBlendFactor BlendFactor(D3DBLEND p_blend, bool p_alphaChannel);

	SDL_Window* m_window = nullptr;

	// Context
	SceGxmContext* m_context = nullptr;
	void* m_contextHostMem = nullptr;
	SceUID m_vdmRingUid = -1;
	SceUID m_vertexRingUid = -1;
	SceUID m_fragmentRingUid = -1;
	SceUID m_fragmentUsseRingUid = -1;
	SceGxmShaderPatcher* m_patcher = nullptr;
	SceUID m_patcherBufferUid = -1;
	SceUID m_patcherVertexUsseUid = -1;
	SceUID m_patcherFragmentUsseUid = -1;

	// Display (three buffers rotated through the display queue)
	SceGxmRenderTarget* m_displayTarget = nullptr;
	void* m_displayBuffers[GXM_DISPLAY_BUFFERS] = {};
	SceUID m_displayBufferUids[GXM_DISPLAY_BUFFERS] = {-1, -1, -1};
	SceGxmColorSurface m_displaySurfaces[GXM_DISPLAY_BUFFERS];
	SceGxmSyncObject* m_displaySyncs[GXM_DISPLAY_BUFFERS] = {};
	int m_backBuffer = 0;
	int m_frontBuffer = 1;

	// Offscreen scene target (persistent across frames)
	SceGxmRenderTarget* m_sceneTarget = nullptr;
	void* m_sceneColor = nullptr;
	SceGxmColorSurface m_sceneSurface;
	SceGxmTexture m_sceneTexture;
	void* m_sceneDepth = nullptr;
	SceUID m_sceneDepthUid = -1;
	SceGxmDepthStencilSurface m_sceneDepthSurface;
	int m_sceneW = 0;
	int m_sceneH = 0;
	int m_sceneStride = 0;
	int m_canvasW = 0; // presented region of the logical frame (UpdateViewport)
	int m_canvasH = 0;
	// Hardware anti-aliasing for the scene target (the display pass never multisamples).
	// Tile-based rendering makes 4x nearly free in fill; it costs a 4x depth buffer only.
	SceGxmMultisampleMode m_sceneMsaa = SCE_GXM_MULTISAMPLE_4X;

	// Shaders
	const SceGxmProgram* m_vertexGxp = nullptr;
	SceGxmShaderPatcherId m_vertexId = nullptr;
	SceGxmVertexProgram* m_vertexProgram = nullptr;
	const SceGxmProgramParameter* m_uViewport = nullptr;
	GxmFragmentVariant m_fragColor;
	GxmFragmentVariant m_fragTexture;
	std::vector<GxmPatchedFragment> m_patchedFragments;

	// Frames
	GxmFrameSlot m_slots[GXM_FRAME_SLOTS];
	Uint64 m_frame = 0;
	bool m_sceneActive = false;
	bool m_inPresent = false;
	int m_borderClearFrames = 0;
	Uint16* m_sequentialIndices = nullptr;

	std::vector<GxmTexture> m_textures;

	Uint32 m_statDraws = 0;
	Uint32 m_statVertices = 0;
	bool m_ringOverflowLogged = false;
};

static bool g_gxmInitialized;

static void DisplayCallback(const void* p_callbackData)
{
	const GxmDisplayData* data = (const GxmDisplayData*) p_callbackData;
	SceDisplayFrameBuf framebuf;
	memset(&framebuf, 0, sizeof(framebuf));
	framebuf.size = sizeof(framebuf);
	framebuf.base = data->m_address;
	framebuf.pitch = GXM_DISPLAY_STRIDE;
	framebuf.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
	framebuf.width = GXM_DISPLAY_WIDTH;
	framebuf.height = GXM_DISPLAY_HEIGHT;
	sceDisplaySetFrameBuf(&framebuf, SCE_DISPLAY_SETBUF_NEXTFRAME);
	sceDisplayWaitSetFrameBuf();
}

bool MiniwinGxm_Available()
{
	return true;
}

Uint32 MiniwinGxm_PrepareWindowFlags()
{
	return 0;
}

MiniwinRenderBackend* MiniwinGxm_Create(SDL_Window* p_window, int p_width, int p_height)
{
	MiniwinGxmBackend* backend = new MiniwinGxmBackend();
	backend->m_width = p_width;
	backend->m_height = p_height;
	if (!backend->Init(p_window)) {
		delete backend;
		return nullptr;
	}
	return backend;
}

// --- Initialization ---

bool MiniwinGxmBackend::Init(SDL_Window* p_window)
{
	m_window = p_window;

	if (!g_gxmInitialized) {
		SceGxmInitializeParams params;
		memset(&params, 0, sizeof(params));
		params.flags = 0;
		params.displayQueueMaxPendingCount = GXM_PENDING_SWAPS;
		params.displayQueueCallback = DisplayCallback;
		params.displayQueueCallbackDataSize = sizeof(GxmDisplayData);
		params.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
		int err = sceGxmInitialize(&params);
		if (err < 0) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmInitialize failed: 0x%08x", err);
			return false;
		}
		g_gxmInitialized = true;

		// System dialogs (the IME keyboard for name entry) draw themselves into our
		// display buffer from Present; they want the common-dialog config set once.
		SceCommonDialogConfigParam dialogConfig;
		sceCommonDialogConfigParamInit(&dialogConfig);
		sceCommonDialogSetConfigParam(&dialogConfig);
	}

	if (!MiniwinGxm_PoolInit(GXM_CDRAM_POOL_BYTES)) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: CDRAM pool allocation failed");
		return false;
	}

	// RACERS_GXM_MSAA=0|2|4 (default 4) selects the scene anti-aliasing level.
	if (const char* msaaEnv = getenv("RACERS_GXM_MSAA")) {
		int samples = SDL_atoi(msaaEnv);
		m_sceneMsaa = samples >= 4   ? SCE_GXM_MULTISAMPLE_4X
					  : samples == 2 ? SCE_GXM_MULTISAMPLE_2X
									 : SCE_GXM_MULTISAMPLE_NONE;
	}

	if (!InitContext() || !InitDisplay() || !InitShaders() || !InitFrameSlots()) {
		return false;
	}

	m_sequentialIndices =
		(Uint16*) MiniwinGxm_PoolAlloc(GXM_MAX_SEQUENTIAL_VERTICES * sizeof(Uint16), SCE_GXM_TEXTURE_ALIGNMENT);
	if (!m_sequentialIndices) {
		return false;
	}
	for (Uint32 i = 0; i < GXM_MAX_SEQUENTIAL_VERTICES; i++) {
		m_sequentialIndices[i] = (Uint16) i;
	}

	UpdateViewport();
	if (!m_sceneTarget) {
		return false;
	}

	SDL_LogInfo(
		LOG_CATEGORY_MINIWIN,
		"GXM renderer: %dx%d display, %dx%d scene (%dx MSAA), logical %dx%d",
		GXM_DISPLAY_WIDTH,
		GXM_DISPLAY_HEIGHT,
		m_sceneW,
		m_sceneH,
		m_sceneMsaa == SCE_GXM_MULTISAMPLE_4X   ? 4
		: m_sceneMsaa == SCE_GXM_MULTISAMPLE_2X ? 2
												: 1,
		m_width,
		m_height
	);
	return true;
}

bool MiniwinGxmBackend::InitContext()
{
	void* vdmRing = MiniwinGxm_MemAlloc(
		SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
		SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE,
		4,
		SCE_GXM_MEMORY_ATTRIB_READ,
		&m_vdmRingUid,
		"racers_vdm_ring"
	);
	void* vertexRing = MiniwinGxm_MemAlloc(
		SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
		SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE,
		4,
		SCE_GXM_MEMORY_ATTRIB_READ,
		&m_vertexRingUid,
		"racers_vertex_ring"
	);
	void* fragmentRing = MiniwinGxm_MemAlloc(
		SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
		SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE,
		4,
		SCE_GXM_MEMORY_ATTRIB_READ,
		&m_fragmentRingUid,
		"racers_fragment_ring"
	);
	unsigned int fragmentUsseOffset = 0;
	void* fragmentUsseRing = MiniwinGxm_FragmentUsseAlloc(
		SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE,
		&m_fragmentUsseRingUid,
		&fragmentUsseOffset
	);
	if (!vdmRing || !vertexRing || !fragmentRing || !fragmentUsseRing) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: context ring buffer allocation failed");
		return false;
	}

	SceGxmContextParams contextParams;
	memset(&contextParams, 0, sizeof(contextParams));
	m_contextHostMem = SDL_malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
	contextParams.hostMem = m_contextHostMem;
	contextParams.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
	contextParams.vdmRingBufferMem = vdmRing;
	contextParams.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
	contextParams.vertexRingBufferMem = vertexRing;
	contextParams.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
	contextParams.fragmentRingBufferMem = fragmentRing;
	contextParams.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
	contextParams.fragmentUsseRingBufferMem = fragmentUsseRing;
	contextParams.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
	contextParams.fragmentUsseRingBufferOffset = fragmentUsseOffset;

	int err = sceGxmCreateContext(&contextParams, &m_context);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmCreateContext failed: 0x%08x", err);
		return false;
	}

	const unsigned int patcherBufferSize = 64 * 1024;
	const unsigned int patcherVertexUsseSize = 64 * 1024;
	const unsigned int patcherFragmentUsseSize = 64 * 1024;
	void* patcherBuffer = MiniwinGxm_MemAlloc(
		SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
		patcherBufferSize,
		4,
		SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
		&m_patcherBufferUid,
		"racers_patcher"
	);
	unsigned int patcherVertexUsseOffset = 0;
	unsigned int patcherFragmentUsseOffset = 0;
	void* patcherVertexUsse =
		MiniwinGxm_VertexUsseAlloc(patcherVertexUsseSize, &m_patcherVertexUsseUid, &patcherVertexUsseOffset);
	void* patcherFragmentUsse =
		MiniwinGxm_FragmentUsseAlloc(patcherFragmentUsseSize, &m_patcherFragmentUsseUid, &patcherFragmentUsseOffset);
	if (!patcherBuffer || !patcherVertexUsse || !patcherFragmentUsse) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: shader patcher memory allocation failed");
		return false;
	}

	SceGxmShaderPatcherParams patcherParams;
	memset(&patcherParams, 0, sizeof(patcherParams));
	patcherParams.hostAllocCallback = MiniwinGxm_PatcherHostAlloc;
	patcherParams.hostFreeCallback = MiniwinGxm_PatcherHostFree;
	patcherParams.bufferMem = patcherBuffer;
	patcherParams.bufferMemSize = patcherBufferSize;
	patcherParams.vertexUsseMem = patcherVertexUsse;
	patcherParams.vertexUsseMemSize = patcherVertexUsseSize;
	patcherParams.vertexUsseOffset = patcherVertexUsseOffset;
	patcherParams.fragmentUsseMem = patcherFragmentUsse;
	patcherParams.fragmentUsseMemSize = patcherFragmentUsseSize;
	patcherParams.fragmentUsseOffset = patcherFragmentUsseOffset;

	err = sceGxmShaderPatcherCreate(&patcherParams, &m_patcher);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmShaderPatcherCreate failed: 0x%08x", err);
		return false;
	}
	return true;
}

bool MiniwinGxmBackend::InitDisplay()
{
	SceGxmRenderTargetParams params;
	memset(&params, 0, sizeof(params));
	params.flags = 0;
	params.width = GXM_DISPLAY_WIDTH;
	params.height = GXM_DISPLAY_HEIGHT;
	params.scenesPerFrame = 1;
	params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
	params.multisampleLocations = 0;
	params.driverMemBlock = -1;
	int err = sceGxmCreateRenderTarget(&params, &m_displayTarget);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmCreateRenderTarget(display) failed: 0x%08x", err);
		return false;
	}

	for (int i = 0; i < GXM_DISPLAY_BUFFERS; i++) {
		m_displayBuffers[i] = MiniwinGxm_MemAlloc(
			SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
			4 * GXM_DISPLAY_STRIDE * GXM_DISPLAY_HEIGHT,
			SCE_GXM_COLOR_SURFACE_ALIGNMENT,
			SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
			&m_displayBufferUids[i],
			"racers_display"
		);
		if (!m_displayBuffers[i]) {
			return false;
		}
		memset(m_displayBuffers[i], 0, 4 * GXM_DISPLAY_STRIDE * GXM_DISPLAY_HEIGHT);

		err = sceGxmColorSurfaceInit(
			&m_displaySurfaces[i],
			SCE_GXM_COLOR_FORMAT_A8B8G8R8,
			SCE_GXM_COLOR_SURFACE_LINEAR,
			SCE_GXM_COLOR_SURFACE_SCALE_NONE,
			SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
			GXM_DISPLAY_WIDTH,
			GXM_DISPLAY_HEIGHT,
			GXM_DISPLAY_STRIDE,
			m_displayBuffers[i]
		);
		if (err < 0) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmColorSurfaceInit(display) failed: 0x%08x", err);
			return false;
		}
		err = sceGxmSyncObjectCreate(&m_displaySyncs[i]);
		if (err < 0) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmSyncObjectCreate failed: 0x%08x", err);
			return false;
		}
	}
	return true;
}

bool MiniwinGxmBackend::InitShaders()
{
	m_vertexGxp = MiniwinGxm_GetShader(MINIWIN_GXM_SHADER_TL_VERTEX);
	m_fragColor.m_gxp = MiniwinGxm_GetShader(MINIWIN_GXM_SHADER_TL_FRAGMENT_COLOR);
	m_fragTexture.m_gxp = MiniwinGxm_GetShader(MINIWIN_GXM_SHADER_TL_FRAGMENT_TEXTURE);
	if (!m_vertexGxp || !m_fragColor.m_gxp || !m_fragTexture.m_gxp) {
		return false;
	}

	int err = sceGxmShaderPatcherRegisterProgram(m_patcher, m_vertexGxp, &m_vertexId);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: register vertex program failed: 0x%08x", err);
		return false;
	}
	GxmFragmentVariant* variants[2] = {&m_fragColor, &m_fragTexture};
	for (GxmFragmentVariant* variant : variants) {
		err = sceGxmShaderPatcherRegisterProgram(m_patcher, variant->m_gxp, &variant->m_id);
		if (err < 0) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: register fragment program failed: 0x%08x", err);
			return false;
		}
		variant->m_uOps = sceGxmProgramFindParameterByName(variant->m_gxp, "uOps");
		variant->m_uAlphaTest = sceGxmProgramFindParameterByName(variant->m_gxp, "uAlphaTest");
		const SceGxmProgramParameter* texture = sceGxmProgramFindParameterByName(variant->m_gxp, "uTexture");
		variant->m_textureUnit = texture ? sceGxmProgramParameterGetResourceIndex(texture) : 0;
		if (!variant->m_uOps || !variant->m_uAlphaTest) {
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: fragment program is missing its uniforms");
			return false;
		}
	}

	const SceGxmProgramParameter* aPos = sceGxmProgramFindParameterByName(m_vertexGxp, "aPos");
	const SceGxmProgramParameter* aColor = sceGxmProgramFindParameterByName(m_vertexGxp, "aColor");
	const SceGxmProgramParameter* aSpecular = sceGxmProgramFindParameterByName(m_vertexGxp, "aSpecular");
	const SceGxmProgramParameter* aUV = sceGxmProgramFindParameterByName(m_vertexGxp, "aUV");
	m_uViewport = sceGxmProgramFindParameterByName(m_vertexGxp, "uViewport");
	if (!aPos || !aColor || !aSpecular || !aUV || !m_uViewport) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: vertex program is missing attributes or uniforms");
		return false;
	}

	SceGxmVertexAttribute attributes[4];
	memset(attributes, 0, sizeof(attributes));
	attributes[0].streamIndex = 0;
	attributes[0].offset = offsetof(D3DTLVERTEX, sx);
	attributes[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
	attributes[0].componentCount = 4;
	attributes[0].regIndex = sceGxmProgramParameterGetResourceIndex(aPos);
	attributes[1].streamIndex = 0;
	attributes[1].offset = offsetof(D3DTLVERTEX, color);
	attributes[1].format = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
	attributes[1].componentCount = 4;
	attributes[1].regIndex = sceGxmProgramParameterGetResourceIndex(aColor);
	attributes[2].streamIndex = 0;
	attributes[2].offset = offsetof(D3DTLVERTEX, specular);
	attributes[2].format = SCE_GXM_ATTRIBUTE_FORMAT_U8N;
	attributes[2].componentCount = 4;
	attributes[2].regIndex = sceGxmProgramParameterGetResourceIndex(aSpecular);
	attributes[3].streamIndex = 0;
	attributes[3].offset = offsetof(D3DTLVERTEX, tu);
	attributes[3].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
	attributes[3].componentCount = 2;
	attributes[3].regIndex = sceGxmProgramParameterGetResourceIndex(aUV);

	SceGxmVertexStream stream;
	stream.stride = sizeof(D3DTLVERTEX);
	stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_16BIT;

	err = sceGxmShaderPatcherCreateVertexProgram(m_patcher, m_vertexId, attributes, 4, &stream, 1, &m_vertexProgram);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmShaderPatcherCreateVertexProgram failed: 0x%08x", err);
		return false;
	}
	return true;
}

bool MiniwinGxmBackend::InitFrameSlots()
{
	volatile unsigned int* notifications = sceGxmGetNotificationRegion();
	for (int i = 0; i < GXM_FRAME_SLOTS; i++) {
		GxmFrameSlot& slot = m_slots[i];
		Uint8* ring = (Uint8*) MiniwinGxm_MemAlloc(
			SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
			GXM_VERTEX_RING_BYTES + GXM_INDEX_RING_BYTES,
			16,
			SCE_GXM_MEMORY_ATTRIB_READ,
			&slot.m_ringUid,
			"racers_frame_ring"
		);
		if (!ring) {
			return false;
		}
		slot.m_vertexRing = ring;
		slot.m_indexRing = ring + GXM_VERTEX_RING_BYTES;
		slot.m_notification.address = notifications + i;
		slot.m_notificationBase = notifications[i];
		slot.m_notification.value = slot.m_notificationBase;
	}
	return true;
}

// The persistent scene surface: the logical resolution in MINIWIN_RESOLUTION_ORIGINAL mode,
// otherwise the letterboxed on-screen size, so the composite is a 1:1 copy.
bool MiniwinGxmBackend::EnsureSceneTarget(int p_width, int p_height)
{
	if (m_sceneTarget && m_sceneW == p_width && m_sceneH == p_height) {
		return true;
	}
	DestroySceneTarget();

	int stride = GXM_ALIGN(p_width, 64);
	size_t colorSize = (size_t) stride * p_height * 4;
	m_sceneColor = MiniwinGxm_PoolAlloc(colorSize, 256);
	if (!m_sceneColor) {
		return false;
	}
	memset(m_sceneColor, 0, colorSize);

	// With multisampling the color surface stays at pixel resolution: the tile unit resolves
	// the samples as it writes them out. Only the depth buffer is allocated per sample.
	int err = sceGxmColorSurfaceInit(
		&m_sceneSurface,
		SCE_GXM_COLOR_FORMAT_A8B8G8R8,
		SCE_GXM_COLOR_SURFACE_LINEAR,
		m_sceneMsaa == SCE_GXM_MULTISAMPLE_NONE ? SCE_GXM_COLOR_SURFACE_SCALE_NONE
												: SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE,
		SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
		p_width,
		p_height,
		stride,
		m_sceneColor
	);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmColorSurfaceInit(scene) failed: 0x%08x", err);
		return false;
	}

	unsigned int alignedW = GXM_ALIGN(p_width, SCE_GXM_TILE_SIZEX);
	unsigned int alignedH = GXM_ALIGN(p_height, SCE_GXM_TILE_SIZEY);
	if (m_sceneMsaa == SCE_GXM_MULTISAMPLE_4X) {
		alignedW *= 2;
		alignedH *= 2;
	}
	else if (m_sceneMsaa == SCE_GXM_MULTISAMPLE_2X) {
		alignedW *= 2;
	}
	m_sceneDepth = MiniwinGxm_MemAlloc(
		SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
		4 * alignedW * alignedH,
		SCE_GXM_DEPTHSTENCIL_SURFACE_ALIGNMENT,
		SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
		&m_sceneDepthUid,
		"racers_scene_depth"
	);
	if (!m_sceneDepth) {
		return false;
	}
	err = sceGxmDepthStencilSurfaceInit(
		&m_sceneDepthSurface,
		SCE_GXM_DEPTH_STENCIL_FORMAT_DF32,
		SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
		alignedW,
		m_sceneDepth,
		nullptr
	);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmDepthStencilSurfaceInit failed: 0x%08x", err);
		return false;
	}

	SceGxmRenderTargetParams params;
	memset(&params, 0, sizeof(params));
	params.width = p_width;
	params.height = p_height;
	params.scenesPerFrame = 1;
	params.multisampleMode = (uint16_t) m_sceneMsaa;
	params.driverMemBlock = -1;
	err = sceGxmCreateRenderTarget(&params, &m_sceneTarget);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmCreateRenderTarget(scene) failed: 0x%08x", err);
		m_sceneTarget = nullptr;
		return false;
	}

	err = sceGxmTextureInitLinearStrided(
		&m_sceneTexture,
		m_sceneColor,
		SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
		p_width,
		p_height,
		stride * 4
	);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmTextureInitLinearStrided(scene) failed: 0x%08x", err);
		return false;
	}
	sceGxmTextureSetMinFilter(&m_sceneTexture, SCE_GXM_TEXTURE_FILTER_LINEAR);
	sceGxmTextureSetMagFilter(&m_sceneTexture, SCE_GXM_TEXTURE_FILTER_LINEAR);
	sceGxmTextureSetUAddrMode(&m_sceneTexture, SCE_GXM_TEXTURE_ADDR_CLAMP);
	sceGxmTextureSetVAddrMode(&m_sceneTexture, SCE_GXM_TEXTURE_ADDR_CLAMP);

	m_sceneW = p_width;
	m_sceneH = p_height;
	m_sceneStride = stride;
	return true;
}

void MiniwinGxmBackend::DestroySceneTarget()
{
	if (!m_sceneTarget && !m_sceneColor && !m_sceneDepth) {
		return;
	}
	if (m_context) {
		sceGxmFinish(m_context);
	}
	if (m_sceneTarget) {
		sceGxmDestroyRenderTarget(m_sceneTarget);
		m_sceneTarget = nullptr;
	}
	if (m_sceneColor) {
		MiniwinGxm_PoolFree(m_sceneColor);
		m_sceneColor = nullptr;
	}
	if (m_sceneDepth) {
		MiniwinGxm_MemFree(m_sceneDepthUid);
		m_sceneDepth = nullptr;
		m_sceneDepthUid = -1;
	}
	m_sceneW = m_sceneH = m_sceneStride = 0;
}

// Fits the logical resolution into the display (letterbox or stretch) and keeps the scene
// target sized to match. Must not run while a scene is active.
void MiniwinGxmBackend::UpdateViewport()
{
	int dw = GXM_DISPLAY_WIDTH;
	int dh = GXM_DISPLAY_HEIGHT;
	m_drawableW = dw;
	m_drawableH = dh;

	// The presented region of the logical frame: the whole frame, or the 640x480 2D
	// canvas corner while the game is in its menus (see MiniwinSet2DCanvas).
	int canvasW = m_width;
	int canvasH = m_height;
	MiniwinGet2DCanvas(m_width, m_height, &canvasW, &canvasH);
	m_canvasW = canvasW;
	m_canvasH = canvasH;

	int vpW = dw;
	int vpH = dh;
	if (MiniwinGetScaleMode() == MINIWIN_SCALE_LETTERBOX) {
		vpH = (int) ((float) dw * (float) canvasH / (float) canvasW);
		if (vpH > dh) {
			vpH = dh;
			vpW = (int) ((float) dh * (float) canvasW / (float) canvasH);
		}
	}
	int vpX = (dw - vpW) / 2;
	int vpY = (dh - vpH) / 2;
	if (vpX != m_vpX || vpY != m_vpY || vpW != m_vpW || vpH != m_vpH) {
		m_vpX = vpX;
		m_vpY = vpY;
		m_vpW = vpW;
		m_vpH = vpH;
		m_borderClearFrames = GXM_DISPLAY_BUFFERS;
	}

	if (MiniwinGetRenderResolution() == MINIWIN_RESOLUTION_ORIGINAL) {
		EnsureSceneTarget(m_width, m_height);
	}
	else {
		// Size the scene so the presented canvas region maps 1:1 onto the viewport (the
		// whole frame normally; a larger-than-display target while the canvas crops it).
		// Capped at the larger of the display and the logical frame: a stretched canvas
		// would otherwise ask for 1440x617, and menus do not need the exact mapping.
		int sceneW = (int) ((long) vpW * m_width / canvasW);
		int sceneH = (int) ((long) vpH * m_height / canvasH);
		int maxW = dw > m_width ? dw : m_width;
		int maxH = dh > m_height ? dh : m_height;
		EnsureSceneTarget(sceneW > maxW ? maxW : sceneW, sceneH > maxH ? maxH : sceneH);
	}
}

void MiniwinGxmBackend::Resize(int p_width, int p_height)
{
	m_width = p_width;
	m_height = p_height;
	// The scene target follows at the next Present (it cannot be recreated mid-scene).
}

MiniwinGxmBackend::~MiniwinGxmBackend()
{
	if (m_context) {
		if (m_sceneActive) {
			sceGxmEndScene(m_context, nullptr, nullptr);
		}
		sceGxmDisplayQueueFinish();
		sceGxmFinish(m_context);
	}
	for (GxmTexture& texture : m_textures) {
		if (texture.m_alive && texture.m_data) {
			MiniwinGxm_PoolFree(texture.m_data);
		}
	}
	for (GxmFrameSlot& slot : m_slots) {
		for (void* ptr : slot.m_deferredFree) {
			MiniwinGxm_PoolFree(ptr);
		}
		MiniwinGxm_MemFree(slot.m_ringUid);
	}
	DestroySceneTarget();
	if (m_patcher) {
		for (GxmPatchedFragment& patched : m_patchedFragments) {
			sceGxmShaderPatcherReleaseFragmentProgram(m_patcher, patched.m_program);
		}
		if (m_vertexProgram) {
			sceGxmShaderPatcherReleaseVertexProgram(m_patcher, m_vertexProgram);
		}
		sceGxmShaderPatcherDestroy(m_patcher);
	}
	for (int i = 0; i < GXM_DISPLAY_BUFFERS; i++) {
		if (m_displaySyncs[i]) {
			sceGxmSyncObjectDestroy(m_displaySyncs[i]);
		}
		MiniwinGxm_MemFree(m_displayBufferUids[i]);
	}
	if (m_displayTarget) {
		sceGxmDestroyRenderTarget(m_displayTarget);
	}
	if (m_context) {
		sceGxmDestroyContext(m_context);
	}
	MiniwinGxm_FragmentUsseFree(m_patcherFragmentUsseUid);
	MiniwinGxm_VertexUsseFree(m_patcherVertexUsseUid);
	MiniwinGxm_MemFree(m_patcherBufferUid);
	MiniwinGxm_FragmentUsseFree(m_fragmentUsseRingUid);
	MiniwinGxm_MemFree(m_fragmentRingUid);
	MiniwinGxm_MemFree(m_vertexRingUid);
	MiniwinGxm_MemFree(m_vdmRingUid);
	SDL_free(m_contextHostMem);
	MiniwinGxm_PoolDestroy();
	MiniwinGxm_ReleaseShaders();
	// Leaving GXM initialised at process exit crashed inside the GPU driver (SceGpuEs4User)
	// during newlib's exit cleanup; the backend is the only GXM user, so terminate here.
	if (g_gxmInitialized) {
		sceGxmTerminate();
		g_gxmInitialized = false;
	}
}

// --- Textures ---

GxmTexture* MiniwinGxmBackend::LookupTexture(Uint32 p_id)
{
	if (p_id == 0 || p_id > m_textures.size()) {
		return nullptr;
	}
	GxmTexture& texture = m_textures[p_id - 1];
	return texture.m_alive ? &texture : nullptr;
}

bool MiniwinGxmBackend::FrameDone(Uint64 p_frame) const
{
	if (p_frame >= m_frame) {
		return false; // not submitted yet
	}
	const GxmFrameSlot& slot = m_slots[p_frame % GXM_FRAME_SLOTS];
	Uint32 completed = *slot.m_notification.address;
	return (Uint32) (completed - slot.m_notificationBase) >= (Uint32) (p_frame + 1);
}

void MiniwinGxmBackend::DeferFree(void* p_ptr, Uint64 p_frame)
{
	m_slots[p_frame % GXM_FRAME_SLOTS].m_deferredFree.push_back(p_ptr);
}

// Linear GXM textures pad each row to 8 pixels.
bool MiniwinGxmBackend::AllocateTextureStorage(GxmTexture& p_texture, int p_width, int p_height)
{
	size_t stride = (size_t) GXM_ALIGN(p_width, 8) * 4;
	size_t size = stride * (size_t) p_height;
	void* data = MiniwinGxm_PoolAlloc(size, SCE_GXM_TEXTURE_ALIGNMENT);
	if (!data) {
		return false;
	}
	SceGxmTexture descriptor;
	int err = sceGxmTextureInitLinear(
		&descriptor,
		data,
		SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR,
		(unsigned int) p_width,
		(unsigned int) p_height,
		1
	);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmTextureInitLinear(%dx%d) failed: 0x%08x", p_width, p_height, err);
		MiniwinGxm_PoolFree(data);
		return false;
	}
	p_texture.m_texture = descriptor;
	p_texture.m_data = data;
	p_texture.m_width = p_width;
	p_texture.m_height = p_height;
	p_texture.m_size = size;
	p_texture.m_used = false;
	return true;
}

void MiniwinGxmBackend::FillTexture(GxmTexture& p_texture, const void* p_rgba)
{
	size_t srcPitch = (size_t) p_texture.m_width * 4;
	size_t dstPitch = (size_t) GXM_ALIGN(p_texture.m_width, 8) * 4;
	const Uint8* src = (const Uint8*) p_rgba;
	Uint8* dst = (Uint8*) p_texture.m_data;
	if (srcPitch == dstPitch) {
		memcpy(dst, src, srcPitch * p_texture.m_height);
		return;
	}
	for (int y = 0; y < p_texture.m_height; y++) {
		memcpy(dst + y * dstPitch, src + y * srcPitch, srcPitch);
	}
}

Uint32 MiniwinGxmBackend::CreateTexture(int p_width, int p_height, const void* p_rgba, bool p_mipmaps)
{
	(void) p_mipmaps; // TODO: mip chains (the game's textures are small; none for now)
	if (p_width <= 0 || p_height <= 0 || !p_rgba) {
		return 0;
	}

	GxmTexture texture;
	if (!AllocateTextureStorage(texture, p_width, p_height)) {
		return 0;
	}
	FillTexture(texture, p_rgba);
	texture.m_alive = true;

	for (size_t i = 0; i < m_textures.size(); i++) {
		if (!m_textures[i].m_alive) {
			m_textures[i] = texture;
			return (Uint32) (i + 1);
		}
	}
	m_textures.push_back(texture);
	return (Uint32) m_textures.size();
}

void MiniwinGxmBackend::UpdateTexture(Uint32 p_id, int p_width, int p_height, const void* p_rgba, bool p_mipmaps)
{
	(void) p_mipmaps;
	MiniwinPhaseScope phase(MINIWIN_PHASE_TEXTURE_UPLOAD);
	GxmTexture* texture = LookupTexture(p_id);
	if (!texture || !p_rgba || p_width <= 0 || p_height <= 0) {
		return;
	}

	// The GPU may still be sampling the current storage (a frame in flight): hand that
	// storage to the frame's deferred-free list and write into fresh memory instead of
	// stalling. Also reallocate on a size change.
	bool inFlight = texture->m_used && !FrameDone(texture->m_lastUsedFrame);
	if (inFlight || texture->m_width != p_width || texture->m_height != p_height) {
		void* old = texture->m_data;
		Uint64 oldFrame = texture->m_lastUsedFrame;
		bool oldUsed = texture->m_used;
		if (!AllocateTextureStorage(*texture, p_width, p_height)) {
			return; // the old storage and descriptor stay intact
		}
		if (oldUsed && inFlight) {
			DeferFree(old, oldFrame);
		}
		else {
			MiniwinGxm_PoolFree(old);
		}
	}
	FillTexture(*texture, p_rgba);
}

void MiniwinGxmBackend::DestroyTexture(Uint32 p_id)
{
	GxmTexture* texture = LookupTexture(p_id);
	if (!texture) {
		return;
	}
	if (texture->m_used && !FrameDone(texture->m_lastUsedFrame)) {
		DeferFree(texture->m_data, texture->m_lastUsedFrame);
	}
	else {
		MiniwinGxm_PoolFree(texture->m_data);
	}
	texture->m_data = nullptr;
	texture->m_alive = false;
}

// --- Frame / scene management ---

void MiniwinGxmBackend::EnsureSceneBegun()
{
	if (m_sceneActive || m_inPresent) {
		return;
	}

	GxmFrameSlot& slot = CurrentSlot();
	if (slot.m_hasFrame) {
		// Three frames ago used these rings and may have sampled textures freed since.
		sceGxmNotificationWait(&slot.m_notification);
		for (void* ptr : slot.m_deferredFree) {
			MiniwinGxm_PoolFree(ptr);
		}
		slot.m_deferredFree.clear();
	}
	slot.m_vertexUsed = 0;
	slot.m_indexUsed = 0;

	int err =
		sceGxmBeginScene(m_context, 0, m_sceneTarget, nullptr, nullptr, nullptr, &m_sceneSurface, &m_sceneDepthSurface);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmBeginScene(scene) failed: 0x%08x", err);
		return;
	}
	sceGxmSetViewportEnable(m_context, SCE_GXM_VIEWPORT_ENABLED);
	sceGxmSetViewport(m_context, m_sceneW * 0.5f, m_sceneW * 0.5f, m_sceneH * 0.5f, -m_sceneH * 0.5f, 0.5f, 0.5f);
	m_sceneActive = true;
}

void MiniwinGxmBackend::EndActiveScene(const SceGxmNotification* p_notification)
{
	if (!m_sceneActive) {
		return;
	}
	sceGxmEndScene(m_context, nullptr, p_notification);
	m_sceneActive = false;
}

void MiniwinGxmBackend::BeginScene()
{
}

void MiniwinGxmBackend::EndScene()
{
}

// --- State mapping ---

SceGxmDepthFunc MiniwinGxmBackend::DepthFunc(D3DCMPFUNC p_func)
{
	switch (p_func) {
	case D3DCMP_NEVER:
		return SCE_GXM_DEPTH_FUNC_NEVER;
	case D3DCMP_LESS:
		return SCE_GXM_DEPTH_FUNC_LESS;
	case D3DCMP_EQUAL:
		return SCE_GXM_DEPTH_FUNC_EQUAL;
	case D3DCMP_LESSEQUAL:
		return SCE_GXM_DEPTH_FUNC_LESS_EQUAL;
	case D3DCMP_GREATER:
		return SCE_GXM_DEPTH_FUNC_GREATER;
	case D3DCMP_NOTEQUAL:
		return SCE_GXM_DEPTH_FUNC_NOT_EQUAL;
	case D3DCMP_GREATEREQUAL:
		return SCE_GXM_DEPTH_FUNC_GREATER_EQUAL;
	case D3DCMP_ALWAYS:
	default:
		return SCE_GXM_DEPTH_FUNC_ALWAYS;
	}
}

SceGxmBlendFactor MiniwinGxmBackend::BlendFactor(D3DBLEND p_blend, bool p_alphaChannel)
{
	switch (p_blend) {
	case D3DBLEND_ZERO:
		return SCE_GXM_BLEND_FACTOR_ZERO;
	case D3DBLEND_ONE:
		return SCE_GXM_BLEND_FACTOR_ONE;
	case D3DBLEND_SRCCOLOR:
		return p_alphaChannel ? SCE_GXM_BLEND_FACTOR_SRC_ALPHA : SCE_GXM_BLEND_FACTOR_SRC_COLOR;
	case D3DBLEND_INVSRCCOLOR:
		return p_alphaChannel ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case D3DBLEND_SRCALPHA:
		return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
	case D3DBLEND_INVSRCALPHA:
		return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case D3DBLEND_DESTALPHA:
		return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
	case D3DBLEND_INVDESTALPHA:
		return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case D3DBLEND_DESTCOLOR:
		return p_alphaChannel ? SCE_GXM_BLEND_FACTOR_DST_ALPHA : SCE_GXM_BLEND_FACTOR_DST_COLOR;
	case D3DBLEND_INVDESTCOLOR:
		return p_alphaChannel ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case D3DBLEND_SRCALPHASAT:
		return SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	default:
		return SCE_GXM_BLEND_FACTOR_ONE;
	}
}

// Blend state, color mask and the target's multisample mode are baked into GXM fragment
// programs at patch time, so one program is patched (once) per combination the game uses.
SceGxmFragmentProgram* MiniwinGxmBackend::GetFragmentProgram(
	const MiniwinRasterState& p_state,
	bool p_textured,
	bool p_colorWrite
)
{
	SceGxmMultisampleMode msaa = m_inPresent ? SCE_GXM_MULTISAMPLE_NONE : m_sceneMsaa;
	Uint32 key = (p_textured ? 1u : 0u) | (p_colorWrite ? 2u : 0u) | ((Uint32) msaa << 24);
	if (p_state.alphaBlend) {
		key |= 4u | ((Uint32) p_state.srcBlend << 8) | ((Uint32) p_state.destBlend << 16);
	}
	for (const GxmPatchedFragment& patched : m_patchedFragments) {
		if (patched.m_key == key) {
			return patched.m_program;
		}
	}

	SceGxmBlendInfo blend;
	memset(&blend, 0, sizeof(blend));
	blend.colorMask = p_colorWrite ? SCE_GXM_COLOR_MASK_ALL : SCE_GXM_COLOR_MASK_NONE;
	if (p_state.alphaBlend) {
		blend.colorFunc = SCE_GXM_BLEND_FUNC_ADD;
		blend.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
		blend.colorSrc = BlendFactor(p_state.srcBlend, false);
		blend.colorDst = BlendFactor(p_state.destBlend, false);
		blend.alphaSrc = BlendFactor(p_state.srcBlend, true);
		blend.alphaDst = BlendFactor(p_state.destBlend, true);
	}
	else {
		blend.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
		blend.alphaFunc = SCE_GXM_BLEND_FUNC_NONE;
		blend.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
		blend.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
		blend.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
		blend.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
	}

	GxmFragmentVariant& variant = p_textured ? m_fragTexture : m_fragColor;
	SceGxmFragmentProgram* program = nullptr;
	int err = sceGxmShaderPatcherCreateFragmentProgram(
		m_patcher,
		variant.m_id,
		SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
		msaa,
		&blend,
		m_vertexGxp,
		&program
	);
	if (err < 0) {
		SDL_LogError(
			LOG_CATEGORY_MINIWIN,
			"sceGxmShaderPatcherCreateFragmentProgram(key %08x) failed: 0x%08x",
			key,
			err
		);
		return nullptr;
	}
	m_patchedFragments.push_back({key, program});
	return program;
}

// --- Drawing ---

void MiniwinGxmBackend::DrawInternal(
	const MiniwinRasterState& p_state,
	bool p_colorWrite,
	float p_viewportW,
	float p_viewportH,
	const D3DTLVERTEX* p_vertices,
	Uint32 p_vertexCount,
	const Uint16* p_indices,
	Uint32 p_indexCount
)
{
	if (!m_sceneActive || p_vertexCount < 3 || p_vertexCount > GXM_MAX_SEQUENTIAL_VERTICES) {
		return;
	}

	GxmFrameSlot& slot = CurrentSlot();

	// Stream the geometry into this frame's rings (vertices 16-byte aligned, indices 4).
	size_t vertexOffset = GXM_ALIGN(slot.m_vertexUsed, 16);
	size_t vertexBytes = (size_t) p_vertexCount * sizeof(D3DTLVERTEX);
	size_t indexOffset = GXM_ALIGN(slot.m_indexUsed, 4);
	size_t indexBytes = p_indices ? (size_t) p_indexCount * sizeof(Uint16) : 0;
	if (vertexOffset + vertexBytes > GXM_VERTEX_RING_BYTES || indexOffset + indexBytes > GXM_INDEX_RING_BYTES) {
		if (!m_ringOverflowLogged) {
			m_ringOverflowLogged = true;
			SDL_LogError(LOG_CATEGORY_MINIWIN, "GXM: per-frame geometry ring exhausted; dropping draws");
		}
		return;
	}
	D3DTLVERTEX* vertices = (D3DTLVERTEX*) (slot.m_vertexRing + vertexOffset);
	memcpy(vertices, p_vertices, vertexBytes);
	slot.m_vertexUsed = vertexOffset + vertexBytes;

	const void* indexData = m_sequentialIndices;
	Uint32 indexCount = p_vertexCount;
	if (p_indices) {
		Uint16* indices = (Uint16*) (slot.m_indexRing + indexOffset);
		memcpy(indices, p_indices, indexBytes);
		slot.m_indexUsed = indexOffset + indexBytes;
		indexData = indices;
		indexCount = p_indexCount;
	}

	GxmTexture* texture = p_state.textured ? LookupTexture(p_state.textureId) : nullptr;
	bool textured = texture != nullptr;
	SceGxmFragmentProgram* fragmentProgram = GetFragmentProgram(p_state, textured, p_colorWrite);
	if (!fragmentProgram) {
		return;
	}
	GxmFragmentVariant& variant = textured ? m_fragTexture : m_fragColor;

	sceGxmSetVertexProgram(m_context, m_vertexProgram);
	sceGxmSetFragmentProgram(m_context, fragmentProgram);

	void* vertexUniforms = nullptr;
	sceGxmReserveVertexDefaultUniformBuffer(m_context, &vertexUniforms);
	float viewport[2] = {p_viewportW, p_viewportH};
	sceGxmSetUniformDataF(vertexUniforms, m_uViewport, 0, 2, viewport);

	void* fragmentUniforms = nullptr;
	sceGxmReserveFragmentDefaultUniformBuffer(m_context, &fragmentUniforms);
	// Without a texture the sampled color is white, so texture ops degrade to the diffuse
	// term rather than drawing black.
	float ops[4] = {
		textured ? (float) p_state.colorOp
				 : (p_state.colorOp == MiniwinTextureOp::Texture ? 2.0f : (float) p_state.colorOp),
		textured ? (float) p_state.alphaOp
				 : (p_state.alphaOp == MiniwinTextureOp::Texture ? 2.0f : (float) p_state.alphaOp),
		p_state.specular ? 1.0f : 0.0f,
		p_state.colorKeyTest ? 1.0f : 0.0f,
	};
	sceGxmSetUniformDataF(fragmentUniforms, variant.m_uOps, 0, 4, ops);
	float alphaTest[2] = {p_state.alphaTest ? (float) p_state.alphaFunc : 0.0f, p_state.alphaRef};
	sceGxmSetUniformDataF(fragmentUniforms, variant.m_uAlphaTest, 0, 2, alphaTest);

	if (textured) {
		SceGxmTextureFilter filter =
			p_state.textureLinear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
		SceGxmTextureAddrMode addr = p_state.textureWrap ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP;
		sceGxmTextureSetMinFilter(&texture->m_texture, filter);
		sceGxmTextureSetMagFilter(&texture->m_texture, filter);
		sceGxmTextureSetUAddrMode(&texture->m_texture, addr);
		sceGxmTextureSetVAddrMode(&texture->m_texture, addr);
		sceGxmSetFragmentTexture(m_context, variant.m_textureUnit, &texture->m_texture);
		texture->m_used = true;
		texture->m_lastUsedFrame = m_frame;
	}

	SceGxmDepthFunc depthFunc = p_state.zEnable ? DepthFunc(p_state.zFunc) : SCE_GXM_DEPTH_FUNC_ALWAYS;
	SceGxmDepthWriteMode depthWrite =
		(p_state.zEnable && p_state.zWrite) ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED;
	sceGxmSetFrontDepthFunc(m_context, depthFunc);
	sceGxmSetBackDepthFunc(m_context, depthFunc);
	sceGxmSetFrontDepthWriteEnable(m_context, depthWrite);
	sceGxmSetBackDepthWriteEnable(m_context, depthWrite);

	// D3D winds screen-space triangles for a top-left origin; the projection flips Y like
	// the GL backends, so D3D's CCW-cull becomes a CW-cull here (see opengles3/renderer.cpp).
	SceGxmCullMode cull = SCE_GXM_CULL_NONE;
	if (p_state.cullMode == D3DCULL_CCW) {
		cull = SCE_GXM_CULL_CW;
	}
	else if (p_state.cullMode == D3DCULL_CW) {
		cull = SCE_GXM_CULL_CCW;
	}
	sceGxmSetCullMode(m_context, cull);

	sceGxmSetVertexStream(m_context, 0, vertices);
	sceGxmDraw(m_context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indexData, indexCount);

	m_statDraws++;
	m_statVertices += p_vertexCount;
}

void MiniwinGxmBackend::DrawClearQuad(
	float p_x0,
	float p_y0,
	float p_x1,
	float p_y1,
	float p_r,
	float p_g,
	float p_b,
	bool p_color,
	bool p_depth,
	float p_viewportW,
	float p_viewportH
)
{
	Uint32 color = 0xFF000000u | ((Uint32) (p_r * 255.0f + 0.5f) << 16) | ((Uint32) (p_g * 255.0f + 0.5f) << 8) |
				   (Uint32) (p_b * 255.0f + 0.5f);
	D3DTLVERTEX vertices[4];
	memset(vertices, 0, sizeof(vertices));
	for (int i = 0; i < 4; i++) {
		vertices[i].sx = (i == 1 || i == 3) ? p_x1 : p_x0;
		vertices[i].sy = (i >= 2) ? p_y1 : p_y0;
		vertices[i].sz = 1.0f; // the far plane, which is what a Direct3D depth clear writes
		vertices[i].rhw = 1.0f;
		vertices[i].color = color;
	}
	static const Uint16 indices[6] = {0, 1, 2, 2, 1, 3};

	MiniwinRasterState state;
	state.zEnable = p_depth;
	state.zWrite = p_depth;
	state.zFunc = D3DCMP_ALWAYS;
	state.alphaBlend = false;
	state.alphaTest = false;
	state.cullMode = D3DCULL_NONE;
	state.specular = false;
	state.textured = false;
	state.colorKeyTest = false;
	state.colorOp = MiniwinTextureOp::Diffuse;
	state.alphaOp = MiniwinTextureOp::Diffuse;
	DrawInternal(state, p_color, p_viewportW, p_viewportH, vertices, 4, indices, 6);
}

void MiniwinGxmBackend::Clear(const SDL_Rect* p_rect, float p_r, float p_g, float p_b, bool p_color, bool p_depth)
{
	if (!p_color && !p_depth) {
		return;
	}
	EnsureSceneBegun();
	float x0 = 0.0f;
	float y0 = 0.0f;
	float x1 = (float) m_width;
	float y1 = (float) m_height;
	if (p_rect) {
		x0 = (float) p_rect->x;
		y0 = (float) p_rect->y;
		x1 = (float) (p_rect->x + p_rect->w);
		y1 = (float) (p_rect->y + p_rect->h);
	}
	DrawClearQuad(x0, y0, x1, y1, p_r, p_g, p_b, p_color, p_depth, (float) m_width, (float) m_height);
}

void MiniwinGxmBackend::DrawTriangles(
	const MiniwinRasterState& p_state,
	const D3DTLVERTEX* p_vertices,
	Uint32 p_vertexCount,
	const Uint16* p_indices,
	Uint32 p_indexCount
)
{
	EnsureSceneBegun();
	DrawInternal(p_state, true, (float) m_width, (float) m_height, p_vertices, p_vertexCount, p_indices, p_indexCount);
}

void MiniwinGxmBackend::DrawOverlay(
	const D3DTLVERTEX* p_vertices,
	Uint32 p_vertexCount,
	const Uint16* p_indices,
	Uint32 p_indexCount
)
{
	if (!m_inPresent || !p_vertexCount || !p_indexCount) {
		return;
	}
	MiniwinRasterState state;
	state.zEnable = false;
	state.zWrite = false;
	state.alphaBlend = true;
	state.srcBlend = D3DBLEND_SRCALPHA;
	state.destBlend = D3DBLEND_INVSRCALPHA;
	state.alphaTest = false;
	state.cullMode = D3DCULL_NONE;
	state.specular = false;
	state.textured = false;
	state.colorKeyTest = false;
	state.colorOp = MiniwinTextureOp::Diffuse;
	state.alphaOp = MiniwinTextureOp::Diffuse;
	DrawInternal(
		state,
		true,
		(float) m_drawableW,
		(float) m_drawableH,
		p_vertices,
		p_vertexCount,
		p_indices,
		p_indexCount
	);
}

// --- Present ---

void MiniwinGxmBackend::Present()
{
	MiniwinPhaseScope phase(MINIWIN_PHASE_PRESENT);

	// Close the scene pass; the display pass below samples its surface.
	EndActiveScene(nullptr);

	static const char* statsEnv = getenv("RACERS_GL_STATS");
	if (statsEnv) {
		static Uint64 lastNs, minNs, maxNs, sumNs;
		Uint64 nowNs = SDL_GetTicksNS();
		if (lastNs) {
			Uint64 deltaNs = nowNs - lastNs;
			sumNs += deltaNs;
			if (!minNs || deltaNs < minNs) {
				minNs = deltaNs;
			}
			if (deltaNs > maxNs) {
				maxNs = deltaNs;
			}
		}
		lastNs = nowNs;
		if ((m_frame % 100) == 99) {
			SDL_LogInfo(
				LOG_CATEGORY_MINIWIN,
				"frame %llu: %u draws, %u vertices, %u setRS, %u setTex, cdram %u KiB, frame time min/avg/max = "
				"%.1f/%.1f/%.1f ms",
				(unsigned long long) m_frame,
				m_statDraws,
				m_statVertices,
				g_miniwinStatSetRenderState,
				g_miniwinStatSetTexture,
				(unsigned) (MiniwinGxm_PoolInUse() / 1024),
				minNs / 1e6,
				sumNs / 100 / 1e6,
				maxNs / 1e6
			);
			minNs = maxNs = sumNs = 0;
		}
	}
	m_statDraws = 0;
	m_statVertices = 0;
	g_miniwinStatSetRenderState = 0;
	g_miniwinStatSetTexture = 0;

	MiniwinBackend_HandleFrameDump(this, m_frame);

	UpdateViewport();
	if (!m_sceneTarget) {
		return;
	}

	// Display pass: letterboxed composite of the scene surface, then the touch overlay.
	int err = sceGxmBeginScene(
		m_context,
		0,
		m_displayTarget,
		nullptr,
		nullptr,
		m_displaySyncs[m_backBuffer],
		&m_displaySurfaces[m_backBuffer],
		nullptr
	);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmBeginScene(display) failed: 0x%08x", err);
		return;
	}
	m_sceneActive = true;
	m_inPresent = true;
	sceGxmSetViewportEnable(m_context, SCE_GXM_VIEWPORT_ENABLED);
	sceGxmSetViewport(
		m_context,
		GXM_DISPLAY_WIDTH * 0.5f,
		GXM_DISPLAY_WIDTH * 0.5f,
		GXM_DISPLAY_HEIGHT * 0.5f,
		-GXM_DISPLAY_HEIGHT * 0.5f,
		0.5f,
		0.5f
	);

	float dw = (float) m_drawableW;
	float dh = (float) m_drawableH;
	if (m_borderClearFrames > 0) {
		m_borderClearFrames--;
		DrawClearQuad(0.0f, 0.0f, dw, dh, 0.0f, 0.0f, 0.0f, true, false, dw, dh);
	}

	{
		// The scene texture is owned by the backend, not the texture table, so it is bound
		// through a transient table entry for DrawInternal.
		GxmTexture sceneEntry;
		sceneEntry.m_texture = m_sceneTexture;
		sceneEntry.m_width = m_sceneW;
		sceneEntry.m_height = m_sceneH;
		sceneEntry.m_alive = true;
		m_textures.push_back(sceneEntry);
		Uint32 sceneId = (Uint32) m_textures.size();

		// Present the canvas region of the scene (the whole frame when no canvas crop).
		float canvasU = (float) m_canvasW / (float) m_width;
		float canvasV = (float) m_canvasH / (float) m_height;
		int sceneCanvasW = (int) ((long) m_sceneW * m_canvasW / m_width);
		int sceneCanvasH = (int) ((long) m_sceneH * m_canvasH / m_height);
		D3DTLVERTEX vertices[4];
		memset(vertices, 0, sizeof(vertices));
		for (int i = 0; i < 4; i++) {
			vertices[i].sx = (i == 1 || i == 3) ? (float) (m_vpX + m_vpW) : (float) m_vpX;
			vertices[i].sy = (i >= 2) ? (float) (m_vpY + m_vpH) : (float) m_vpY;
			vertices[i].sz = 0.0f;
			vertices[i].rhw = 1.0f;
			vertices[i].color = 0xFFFFFFFFu;
			vertices[i].tu = (i == 1 || i == 3) ? canvasU : 0.0f;
			vertices[i].tv = (i >= 2) ? canvasV : 0.0f;
		}
		static const Uint16 indices[6] = {0, 1, 2, 2, 1, 3};
		MiniwinRasterState state;
		state.zEnable = false;
		state.zWrite = false;
		state.alphaBlend = false;
		state.alphaTest = false;
		state.cullMode = D3DCULL_NONE;
		state.specular = false;
		state.textured = true;
		state.textureId = sceneId;
		state.textureLinear = (m_vpW != sceneCanvasW || m_vpH != sceneCanvasH);
		state.textureWrap = false;
		state.colorKeyTest = false;
		state.colorOp = MiniwinTextureOp::Texture;
		state.alphaOp = MiniwinTextureOp::Diffuse;
		DrawInternal(state, true, dw, dh, vertices, 4, indices, 6);

		m_textures.pop_back();
	}

	MiniwinOverlay_Emit(this);

	GxmFrameSlot& slot = CurrentSlot();
	slot.m_notification.value = slot.m_notificationBase + (Uint32) (m_frame + 1);
	EndActiveScene(&slot.m_notification);
	m_inPresent = false;

	// Let a running system dialog (IME keyboard) composite itself over the frame.
	SceCommonDialogUpdateParam dialogUpdate;
	memset(&dialogUpdate, 0, sizeof(dialogUpdate));
	dialogUpdate.renderTarget.colorFormat = SCE_GXM_COLOR_FORMAT_A8B8G8R8;
	dialogUpdate.renderTarget.surfaceType = SCE_GXM_COLOR_SURFACE_LINEAR;
	dialogUpdate.renderTarget.width = GXM_DISPLAY_WIDTH;
	dialogUpdate.renderTarget.height = GXM_DISPLAY_HEIGHT;
	dialogUpdate.renderTarget.strideInPixels = GXM_DISPLAY_STRIDE;
	dialogUpdate.renderTarget.colorSurfaceData = m_displayBuffers[m_backBuffer];
	dialogUpdate.displaySyncObject = m_displaySyncs[m_backBuffer];
	sceCommonDialogUpdate(&dialogUpdate);

	sceGxmPadHeartbeat(&m_displaySurfaces[m_backBuffer], m_displaySyncs[m_backBuffer]);

	GxmDisplayData displayData;
	displayData.m_address = m_displayBuffers[m_backBuffer];
	sceGxmDisplayQueueAddEntry(m_displaySyncs[m_frontBuffer], m_displaySyncs[m_backBuffer], &displayData);
	m_frontBuffer = m_backBuffer;
	m_backBuffer = (m_backBuffer + 1) % GXM_DISPLAY_BUFFERS;

	slot.m_frame = m_frame;
	slot.m_hasFrame = true;
	m_frame++;
}

SDL_Surface* MiniwinGxmBackend::ReadBackbuffer()
{
	if (!m_sceneColor || m_sceneActive) {
		return nullptr;
	}
	sceGxmFinish(m_context);

	SDL_Surface* surface = SDL_CreateSurface(m_sceneW, m_sceneH, SDL_PIXELFORMAT_ABGR8888);
	if (!surface) {
		return nullptr;
	}
	const Uint8* src = (const Uint8*) m_sceneColor;
	for (int y = 0; y < m_sceneH; y++) {
		memcpy(
			(Uint8*) surface->pixels + y * surface->pitch,
			src + (size_t) y * m_sceneStride * 4,
			(size_t) m_sceneW * 4
		);
	}
	return surface;
}
