#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vulkan/vulkan.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace mgr::vulkan {
// Conservative proof over every uploaded mip/face, including padding texels.
// Only immutable upload bytes qualify; callers invalidate the proof on GPU writes.
inline bool uploaded_alpha_one(VkFormat format, std::span<const std::byte> data,
                               std::span<const VkBufferImageCopy> regions) {
  const bool rgba8=format==VK_FORMAT_R8G8B8A8_UNORM || format==VK_FORMAT_R8G8B8A8_SRGB ||
                   format==VK_FORMAT_B8G8R8A8_UNORM || format==VK_FORMAT_B8G8R8A8_SRGB;
  const bool bc1rgb=format==VK_FORMAT_BC1_RGB_UNORM_BLOCK || format==VK_FORMAT_BC1_RGB_SRGB_BLOCK;
  const bool bc1rgba=format==VK_FORMAT_BC1_RGBA_UNORM_BLOCK || format==VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
  if ((!rgba8 && !bc1rgb && !bc1rgba) || regions.empty()) return false;
  for (const auto &region:regions) {
    const auto extent=region.imageExtent;
    if (!extent.width || !extent.height || extent.depth!=1 || region.bufferRowLength ||
        region.bufferImageHeight || region.imageSubresource.layerCount!=1 ||
        region.imageOffset.x || region.imageOffset.y || region.imageOffset.z) return false;
    const uint64_t count=rgba8 ? uint64_t(extent.width)*extent.height :
        ((uint64_t(extent.width)+3)/4)*((uint64_t(extent.height)+3)/4);
    const uint64_t stride=rgba8 ? 4:8;
    if (region.bufferOffset>data.size() || count>(data.size()-region.bufferOffset)/stride) return false;
    const auto *bytes=data.data()+region.bufferOffset;
    if (rgba8) {
      uint64_t pixel = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
      const auto *u8_bytes = reinterpret_cast<const uint8_t *>(bytes);
      for (; pixel + 16 <= count; pixel += 16) {
        const uint8x16x4_t px = vld4q_u8(u8_bytes + pixel * 4);
        if (vminvq_u8(px.val[3]) != 255) return false;
      }
#endif
      for (; pixel < count; ++pixel)
        if (bytes[pixel * 4 + 3] != std::byte{255}) return false;
    } else if (bc1rgba) {
      for (uint64_t block=0;block<count;++block) {
        const auto *p=bytes+block*8;
        auto u8=[](std::byte b){return uint32_t(b);};
        const uint32_t first=u8(p[0])|(u8(p[1])<<8), second=u8(p[2])|(u8(p[3])<<8);
        const uint32_t indices=u8(p[4])|(u8(p[5])<<8)|(u8(p[6])<<16)|(u8(p[7])<<24);
        if (first<=second && (indices&(indices>>1)&0x55555555u)) return false;
      }
    }
  }
  return true;
}
} // namespace mgr::vulkan
