#pragma once
// The deko3d side of Aurora's WebGPU textures, views and samplers. Dawn has no part in them: the
// linker's --wrap (switch/deko/wrap-symbols.txt) sends the WebGPU C functions that create them and
// count their references here, and their handles are pointers to these structs:
//   texture      -> a DkImage in the image heap (format, size, levels, usage from the descriptor)
//   texture view -> a DkImageView of it (levels, format, swizzle) and, once sampled, an image
//                   descriptor slot. Equal views of a texture are one object, as in Dawn: Aurora's bind
//                   group cache is keyed by view handles, and every view costs a descriptor slot.
//   sampler      -> a DkSampler (its descriptor slot comes from descriptors.cpp's cache by key)
// A view holds a reference on its texture. The last release frees the image memory and the descriptor
// slot once the GPU is past the frames that used them.
//
// Thread-safety: creation, references and release from any thread; descriptor slots are the render worker's.
#include <deko3d.h>
#include <webgpu/webgpu.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "dk.h"

namespace aurora::gfx::dk {

struct View;
struct Tex {
    std::atomic<int32_t> refs{1};
    WGPUTextureFormat wformat = WGPUTextureFormat_Undefined;
    DkImageFormat format = DkImageFormat_None;
    uint32_t width = 0, height = 0, layers = 1, mips = 1, samples = 1;
    uint64_t usage = 0;
    bool depth = false, compressed = false, valid = false;
    bool hwCompression = false;  // Maxwell render-target compression (make_texture): the copy engine must not read it
    bool drawable = false;       // DkImageFlags_UsageRender: a copy may draw into it
    uint8_t blockW = 1, blockH = 1, blockBytes = 4;
    DkImage image{};
    swdk::ImageAlloc mem;
    std::string label;
    std::vector<View*> views;  // its live views, not owned (dk_objects.cpp g_viewMutex)
};

struct View {
    std::atomic<int32_t> refs{1};
    Tex* tex = nullptr;
    uint32_t baseMip = 0, mipCount = 1;
    DkImageView view{};  // pImage set to &tex->image
    uint32_t slot = 0;   // the image descriptor (render worker; 0 until first sampled)
};

struct Samp {
    std::atomic<int32_t> refs{1};
    DkSampler sampler{};
    uint64_t key = 0;
    uint32_t slot = 0;  // the descriptor it had last (render worker)
};

inline Tex* find_texture(WGPUTexture t) { return reinterpret_cast<Tex*>(t); }
inline View* find_view(WGPUTextureView v) { return reinterpret_cast<View*>(v); }
inline Samp* find_sampler(WGPUSampler s) { return reinterpret_cast<Samp*>(s); }

// Render worker: the view's image descriptor slot, written on first use (kEmptyImage if none is
// free or the view is invalid)
uint32_t view_slot(View* v);
// A combined handle for a view and a sampler (null sampler: the nearest-clamp one)
DkResHandle texture_handle(View* v, Samp* s);

// Render worker, at the frame's start: descriptor slots of views released since are retired
void objects_frame_start();

// a DkImageView of one level of a texture (transfers, render targets)
DkImageView level_view(Tex* t, uint32_t level);

// The deko3d format of a WebGPU texture format (DkImageFormat_None when unsupported), with its block
// geometry (compressed formats: 4x4 blocks)
struct FormatInfo {
    DkImageFormat format = DkImageFormat_None;
    uint8_t blockW = 1, blockH = 1, blockBytes = 4;
    bool depth = false, compressed = false, canRender = false, can2d = false;
};
FormatInfo format_info(WGPUTextureFormat f);

}  // namespace aurora::gfx::dk
