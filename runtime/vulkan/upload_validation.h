#pragma once
#include "backend.h"
#include <algorithm>
#include <stdexcept>
namespace mgr::vulkan {
struct UploadBlock {
  uint32_t width, height, bytes;
};
inline UploadBlock upload_block(VkFormat format) {
  if(format>=VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format<=VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
    constexpr uint32_t blocks[][2]={{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
    const auto &b=blocks[(uint32_t(format)-uint32_t(VK_FORMAT_ASTC_4x4_UNORM_BLOCK))/2];
    return {b[0],b[1],16};
  }
  switch (format) {
  case VK_FORMAT_R8_UNORM:
  case VK_FORMAT_R8_SNORM:
  case VK_FORMAT_R8_UINT:
    return {1, 1, 1};
  case VK_FORMAT_R8G8_UNORM:
  case VK_FORMAT_R8G8_SNORM:
  case VK_FORMAT_R16_UNORM:
  case VK_FORMAT_R16_SFLOAT:
  case VK_FORMAT_R5G6B5_UNORM_PACK16:
  case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
  case VK_FORMAT_A4R4G4B4_UNORM_PACK16:
    return {1, 1, 2};
  case VK_FORMAT_R8G8B8A8_UNORM:
  case VK_FORMAT_R8G8B8A8_SRGB:
  case VK_FORMAT_R8G8B8A8_SNORM:
  case VK_FORMAT_B8G8R8A8_UNORM:
  case VK_FORMAT_B8G8R8A8_SRGB:
  case VK_FORMAT_R16G16_SFLOAT:
  case VK_FORMAT_R16G16_UNORM:
  case VK_FORMAT_R32_SFLOAT:
  case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    return {1, 1, 4};
  case VK_FORMAT_R16G16B16A16_SFLOAT:
  case VK_FORMAT_R16G16B16A16_UNORM:
  case VK_FORMAT_R32G32_SFLOAT:
    return {1, 1, 8};
  case VK_FORMAT_R32G32B32A32_SFLOAT:
    return {1, 1, 16};
  case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
  case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
  case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
  case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
  case VK_FORMAT_BC4_UNORM_BLOCK:
  case VK_FORMAT_BC4_SNORM_BLOCK:
    return {4, 4, 8};
  case VK_FORMAT_BC2_UNORM_BLOCK:
  case VK_FORMAT_BC2_SRGB_BLOCK:
  case VK_FORMAT_BC3_UNORM_BLOCK:
  case VK_FORMAT_BC3_SRGB_BLOCK:
  case VK_FORMAT_BC5_UNORM_BLOCK:
  case VK_FORMAT_BC5_SNORM_BLOCK:
  case VK_FORMAT_BC6H_UFLOAT_BLOCK:
  case VK_FORMAT_BC6H_SFLOAT_BLOCK:
  case VK_FORMAT_BC7_UNORM_BLOCK:
  case VK_FORMAT_BC7_SRGB_BLOCK:
    return {4, 4, 16};
  default:
    throw std::invalid_argument(
        "Upload format not implemented by native frontend");
  }
}
inline uint64_t checked_upload_mul(uint64_t a, uint64_t b) {
  if (b && a > UINT64_MAX / b)
    throw std::invalid_argument("Upload size overflow");
  return a * b;
}
inline uint64_t checked_upload_add(uint64_t a, uint64_t b) {
  if (a > UINT64_MAX - b)
    throw std::invalid_argument("Upload size overflow");
  return a + b;
}
inline void validate_upload(const ImageSpec &spec, size_t bytes,
                            std::span<const VkBufferImageCopy> regions) {
  auto block = upload_block(spec.format);
  if (spec.samples != VK_SAMPLE_COUNT_1_BIT ||
      spec.aspects != VK_IMAGE_ASPECT_COLOR_BIT)
    throw std::invalid_argument("Upload expects single-sample color texture");
  for (const auto &r : regions) {
    if (r.imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
        r.imageSubresource.mipLevel >= spec.mips ||
        r.imageSubresource.mipLevel >= 32 || !r.imageSubresource.layerCount ||
        r.imageSubresource.baseArrayLayer >= spec.layers ||
        r.imageSubresource.layerCount >
            spec.layers - r.imageSubresource.baseArrayLayer ||
        r.imageOffset.x < 0 || r.imageOffset.y < 0 || r.imageOffset.z != 0 ||
        !r.imageExtent.width || !r.imageExtent.height ||
        r.imageExtent.depth != 1)
      throw std::invalid_argument("Invalid upload subresource");
    uint32_t width = std::max(1u, spec.width >> r.imageSubresource.mipLevel),
             height = std::max(1u, spec.height >> r.imageSubresource.mipLevel),
             x = r.imageOffset.x, y = r.imageOffset.y;
    if (x > width || r.imageExtent.width > width - x || y > height ||
        r.imageExtent.height > height - y || x % block.width ||
        y % block.height ||
        (r.imageExtent.width % block.width &&
         x + r.imageExtent.width != width) ||
        (r.imageExtent.height % block.height &&
         y + r.imageExtent.height != height))
      throw std::invalid_argument("Upload extent/block alignment mismatch");
    uint32_t row = r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width,
             rows = r.bufferImageHeight ? r.bufferImageHeight
                                        : r.imageExtent.height;
    if (row < r.imageExtent.width || rows < r.imageExtent.height ||
        (r.bufferRowLength && row % block.width) ||
        (r.bufferImageHeight && rows % block.height) ||
        r.bufferOffset % block.bytes || r.bufferOffset % 4)
      throw std::invalid_argument("Invalid upload pitch or offset");
    uint64_t pitch = ((uint64_t(row) + block.width - 1) / block.width) *
                     block.bytes,
             slice_rows = (uint64_t(rows) + block.height - 1) / block.height,
             copy_rows = (uint64_t(r.imageExtent.height) + block.height - 1) /
                         block.height;
    uint64_t last_row =
        ((uint64_t(r.imageExtent.width) + block.width - 1) / block.width) *
        block.bytes;
    uint64_t offset = checked_upload_mul(r.imageSubresource.layerCount - 1,
                                         checked_upload_mul(pitch, slice_rows));
    uint64_t tail =
        checked_upload_add(checked_upload_mul(copy_rows - 1, pitch), last_row);
    if (r.bufferOffset > bytes ||
        checked_upload_add(offset, tail) > bytes - r.bufferOffset)
      throw std::invalid_argument("Upload reads beyond source buffer");
  }
}
} // namespace mgr::vulkan
