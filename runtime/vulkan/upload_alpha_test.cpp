#include "upload_alpha.h"
#include <array>
#include <iostream>
#include <stdexcept>
#include <vector>
using namespace mgr::vulkan;
int main() {try {
  auto require=[](bool condition){if(!condition)throw std::runtime_error("Upload alpha proof mismatch");};
  VkBufferImageCopy region{};region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.imageExtent={2,2,1};
  std::vector<std::byte> data(16,std::byte{255});
  auto proof=[&](VkFormat f){return uploaded_alpha_one(f,data,std::span(&region,1));};
  require(proof(VK_FORMAT_B8G8R8A8_UNORM));
  data[7]=std::byte{254};require(!proof(VK_FORMAT_B8G8R8A8_UNORM));data[7]=std::byte{255};
  require(!proof(VK_FORMAT_R32_SFLOAT));
  region.bufferOffset=4;require(!proof(VK_FORMAT_B8G8R8A8_UNORM));region.bufferOffset=0;
  region.bufferRowLength=8;require(!proof(VK_FORMAT_B8G8R8A8_UNORM));region.bufferRowLength=0;
  require(!uploaded_alpha_one(VK_FORMAT_B8G8R8A8_UNORM,data,{}));
  region.imageExtent={4,4,1};data.assign(8,std::byte{255});
  data[2]=data[3]=std::byte{0};require(proof(VK_FORMAT_BC1_RGBA_UNORM_BLOCK)); // Four opaque colors.
  data[0]=data[1]=std::byte{0};require(!proof(VK_FORMAT_BC1_RGBA_UNORM_BLOCK)); // Three-color transparent entry.
  require(proof(VK_FORMAT_BC1_RGB_UNORM_BLOCK));
  for(size_t i=4;i<8;++i)data[i]=std::byte{0};
  require(proof(VK_FORMAT_BC1_RGBA_UNORM_BLOCK));
  data[7]=std::byte{192};require(!proof(VK_FORMAT_BC1_RGBA_UNORM_BLOCK)); // Only last index is transparent.
  data[7]=std::byte{0};region.imageExtent={5,4,1};require(!proof(VK_FORMAT_BC1_RGBA_UNORM_BLOCK));
  region.imageExtent={4,4,1};
  std::array<VkBufferImageCopy,2> levels{region,region};levels[1].bufferOffset=8;
  data.resize(16,std::byte{0});data[15]=std::byte{3};
  require(!uploaded_alpha_one(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,data,levels));
  data[15]=std::byte{0};require(uploaded_alpha_one(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,data,levels));
  std::cout<<"Upload alpha bounds/mips/BC1 modes: PASS\n";return 0;
}catch(const std::exception &error){std::cerr<<error.what()<<'\n';return 1;}}
