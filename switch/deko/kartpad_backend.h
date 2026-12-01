#pragma once
#include <webgpu/webgpu.h>
// Native presentation of a completed KartPad frame (including its UI snapshot).
void kartpad_deko_present(WGPUTexture texture, unsigned width, unsigned height);
struct KartPadDepthParams {
  unsigned dstWidth, dstHeight, srcWidth, srcHeight;
  float offsetX, offsetY, scaleX, scaleY;
};
void kartpad_deko_depth_snapshot(WGPUCommandEncoder encoder, WGPUTextureView view,
                                 KartPadDepthParams params, bool reversed);
bool kartpad_deko_depth_read(unsigned x, unsigned y, unsigned &z);
// A clear of one rectangle inside a render pass (Aurora's EFB copy clears): deko3d's clears respect the
// scissor, so this replaces a full-target draw that wrote the color through blending and the depth
// through frag_depth.
void kartpad_deko_pass_clear(WGPURenderPassEncoder pass, const float color[4], bool clearColor, bool clearAlpha,
                             bool clearDepth, float depth, unsigned x, unsigned y, unsigned width, unsigned height);
