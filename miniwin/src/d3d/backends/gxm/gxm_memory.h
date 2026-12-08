#pragma once

// [library:3d] GPU memory helpers for the PlayStation Vita GXM backend: kernel memblocks
// mapped for the GPU, USSE code memory for the shader patcher, and a TLSF-managed pool of
// CDRAM (video memory) for textures and per-frame geometry. Adapted from isle-portable.

#include <psp2/types.h>
#include <stddef.h>

void* MiniwinGxm_PatcherHostAlloc(void* p_userData, unsigned int p_size);
void MiniwinGxm_PatcherHostFree(void* p_userData, void* p_mem);

// Allocates a kernel memblock of the given type and maps it for GPU access (attribs are
// SCE_GXM_MEMORY_ATTRIB_* flags). Returns the base address or nullptr.
void* MiniwinGxm_MemAlloc(
	unsigned int p_type,
	size_t p_size,
	size_t p_alignment,
	int p_attribs,
	SceUID* p_uid,
	const char* p_name
);
void MiniwinGxm_MemFree(SceUID p_uid);

void* MiniwinGxm_VertexUsseAlloc(unsigned int p_size, SceUID* p_uid, unsigned int* p_usseOffset);
void MiniwinGxm_VertexUsseFree(SceUID p_uid);
void* MiniwinGxm_FragmentUsseAlloc(unsigned int p_size, SceUID* p_uid, unsigned int* p_usseOffset);
void MiniwinGxm_FragmentUsseFree(SceUID p_uid);

// CDRAM pool: one large memblock carved up with TLSF so small textures do not each cost a
// 256 KiB-aligned kernel allocation.
bool MiniwinGxm_PoolInit(size_t p_size);
void MiniwinGxm_PoolDestroy();
void* MiniwinGxm_PoolAlloc(size_t p_size, size_t p_alignment);
void MiniwinGxm_PoolFree(void* p_ptr);
size_t MiniwinGxm_PoolInUse();
