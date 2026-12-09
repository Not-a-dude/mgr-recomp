// CPU-only identity and upload-range checks. No Vulkan instance or game input.
#include "renderer.h"
#include "upload_validation.h"
#include <cassert>
#include <iostream>
using namespace mgr::vulkan;
template <class F> void rejects(F f) {
  bool rejected = false;
  try {
    f();
  } catch (const std::invalid_argument &) {
    rejected = true;
  }
  assert(rejected);
}
int main() {
  ResourceTable<int, 0> buffers;
  ResourceTable<int, 1> images;
  auto old = buffers.insert(12);
  assert(buffers.get(old) == 12);
  auto image = images.insert(5);
  rejects([&] { buffers.get(image); });
  buffers.erase(old);
  rejects([&] { buffers.get(old); });
  auto fresh = buffers.insert(13);
  assert(fresh != old && buffers.get(fresh) == 13);
  rejects([&] { buffers.erase(old); });
  // Run a slot through its entire generation range. It must retire rather than
  // ABA.
  uint32_t first_slot = fresh & 0x3fff;
  auto id = fresh;
  for (uint32_t i = 0; i < 65534; ++i) {
    buffers.erase(id);
    id = buffers.insert(1);
  }
  assert((id & 0x3fff) != first_slot);
  rejects([&] { buffers.get(old); });
  ImageSpec s;
  s.width = 4;
  s.height = 4;
  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {4, 4, 1};
  validate_upload(s, 64, std::span(&region, 1));
  rejects([&] { validate_upload(s, 63, std::span(&region, 1)); });
  region.bufferOffset = 4;
  rejects([&] { validate_upload(s, 64, std::span(&region, 1)); });
  region.bufferOffset = 0;
  region.bufferRowLength = 8;
  validate_upload(s, 112, std::span(&region, 1));
  rejects([&] { validate_upload(s, 111, std::span(&region, 1)); });
  region.bufferRowLength = 2;
  rejects([&] { validate_upload(s, 100, std::span(&region, 1)); });
  region.bufferRowLength = 0;
  s.format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
  validate_upload(s, 8, std::span(&region, 1));
  rejects([&] { validate_upload(s, 7, std::span(&region, 1)); });
  region.imageOffset.x = 1;
  rejects([&] { validate_upload(s, 64, std::span(&region, 1)); });
  region.imageOffset.x = 0;
  s.width = 3;
  s.height = 3;
  region.imageExtent = {3, 3, 1};
  validate_upload(s, 8, std::span(&region, 1));
  region.imageSubresource.mipLevel = 33;
  rejects([&] { validate_upload(s, 8, std::span(&region, 1)); });
  std::cout << "native resource identity/upload tests passed\n";
}
