// [library:3d] GPU memory helpers for the GXM backend (see gxm_memory.h).

#include "gxm_memory.h"

#include "miniwin.h"
#include "tlsf.h"

#include <SDL3/SDL.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>

#define GXM_ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

void* MiniwinGxm_PatcherHostAlloc(void* p_userData, unsigned int p_size)
{
	(void) p_userData;
	return SDL_malloc(p_size);
}

void MiniwinGxm_PatcherHostFree(void* p_userData, void* p_mem)
{
	(void) p_userData;
	SDL_free(p_mem);
}

void* MiniwinGxm_MemAlloc(
	unsigned int p_type,
	size_t p_size,
	size_t p_alignment,
	int p_attribs,
	SceUID* p_uid,
	const char* p_name
)
{
	(void) p_alignment; // memblocks are page aligned, which satisfies every GXM alignment

	if (p_type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) {
		p_size = GXM_ALIGN(p_size, 256 * 1024);
	}
	else if (p_type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW) {
		p_size = GXM_ALIGN(p_size, 1024 * 1024);
	}
	else {
		p_size = GXM_ALIGN(p_size, 4 * 1024);
	}

	*p_uid = sceKernelAllocMemBlock(p_name, p_type, p_size, nullptr);
	if (*p_uid < 0) {
		SDL_LogError(
			LOG_CATEGORY_MINIWIN,
			"sceKernelAllocMemBlock(%s, %u) failed: 0x%08x",
			p_name,
			(unsigned) p_size,
			*p_uid
		);
		return nullptr;
	}

	void* mem = nullptr;
	if (sceKernelGetMemBlockBase(*p_uid, &mem) < 0) {
		sceKernelFreeMemBlock(*p_uid);
		return nullptr;
	}

	int err = sceGxmMapMemory(mem, p_size, (SceGxmMemoryAttribFlags) p_attribs);
	if (err < 0) {
		SDL_LogError(LOG_CATEGORY_MINIWIN, "sceGxmMapMemory(%s, %u) failed: 0x%08x", p_name, (unsigned) p_size, err);
		sceKernelFreeMemBlock(*p_uid);
		return nullptr;
	}

	return mem;
}

void MiniwinGxm_MemFree(SceUID p_uid)
{
	void* mem = nullptr;
	if (p_uid < 0 || sceKernelGetMemBlockBase(p_uid, &mem) < 0) {
		return;
	}
	sceGxmUnmapMemory(mem);
	sceKernelFreeMemBlock(p_uid);
}

void* MiniwinGxm_VertexUsseAlloc(unsigned int p_size, SceUID* p_uid, unsigned int* p_usseOffset)
{
	void* mem = nullptr;
	p_size = GXM_ALIGN(p_size, 4096);
	*p_uid = sceKernelAllocMemBlock("vertex_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, p_size, nullptr);
	if (*p_uid < 0 || sceKernelGetMemBlockBase(*p_uid, &mem) < 0) {
		return nullptr;
	}
	if (sceGxmMapVertexUsseMemory(mem, p_size, p_usseOffset) < 0) {
		return nullptr;
	}
	return mem;
}

void MiniwinGxm_VertexUsseFree(SceUID p_uid)
{
	void* mem = nullptr;
	if (p_uid < 0 || sceKernelGetMemBlockBase(p_uid, &mem) < 0) {
		return;
	}
	sceGxmUnmapVertexUsseMemory(mem);
	sceKernelFreeMemBlock(p_uid);
}

void* MiniwinGxm_FragmentUsseAlloc(unsigned int p_size, SceUID* p_uid, unsigned int* p_usseOffset)
{
	void* mem = nullptr;
	p_size = GXM_ALIGN(p_size, 4096);
	*p_uid = sceKernelAllocMemBlock("fragment_usse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, p_size, nullptr);
	if (*p_uid < 0 || sceKernelGetMemBlockBase(*p_uid, &mem) < 0) {
		return nullptr;
	}
	if (sceGxmMapFragmentUsseMemory(mem, p_size, p_usseOffset) < 0) {
		return nullptr;
	}
	return mem;
}

void MiniwinGxm_FragmentUsseFree(SceUID p_uid)
{
	void* mem = nullptr;
	if (p_uid < 0 || sceKernelGetMemBlockBase(p_uid, &mem) < 0) {
		return;
	}
	sceGxmUnmapFragmentUsseMemory(mem);
	sceKernelFreeMemBlock(p_uid);
}

// --- CDRAM pool ---

static SceUID g_poolUid = -1;
static void* g_poolMem;
static tlsf_t g_pool;
static size_t g_poolInUse;

bool MiniwinGxm_PoolInit(size_t p_size)
{
	if (g_pool) {
		return true;
	}
	g_poolMem = MiniwinGxm_MemAlloc(
		SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
		p_size,
		16,
		SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE,
		&g_poolUid,
		"racers_cdram_pool"
	);
	if (!g_poolMem) {
		return false;
	}
	void* control = SDL_malloc(tlsf_size());
	g_pool = tlsf_create(control);
	tlsf_add_pool(g_pool, g_poolMem, p_size);
	return true;
}

void MiniwinGxm_PoolDestroy()
{
	if (!g_pool) {
		return;
	}
	SDL_free(g_pool);
	g_pool = nullptr;
	MiniwinGxm_MemFree(g_poolUid);
	g_poolUid = -1;
	g_poolMem = nullptr;
	g_poolInUse = 0;
}

void* MiniwinGxm_PoolAlloc(size_t p_size, size_t p_alignment)
{
	if (!g_pool) {
		return nullptr;
	}
	void* ptr = tlsf_memalign(g_pool, p_alignment, p_size);
	if (!ptr) {
		SDL_LogError(
			LOG_CATEGORY_MINIWIN,
			"CDRAM pool exhausted: %u bytes requested, %u in use",
			(unsigned) p_size,
			(unsigned) g_poolInUse
		);
		return nullptr;
	}
	g_poolInUse += tlsf_block_size(ptr);
	return ptr;
}

void MiniwinGxm_PoolFree(void* p_ptr)
{
	if (!g_pool || !p_ptr) {
		return;
	}
	g_poolInUse -= tlsf_block_size(p_ptr);
	tlsf_free(g_pool, p_ptr);
}

size_t MiniwinGxm_PoolInUse()
{
	return g_poolInUse;
}
