#pragma once
#include <cstdint>
#include <vulkan/vulkan.h>

namespace mgr::vulkan {
inline constexpr uint32_t query_counter_banks=32;
inline uint64_t query_coverage_bound(VkPrimitiveTopology topology,uint32_t count,
                                     uint32_t instances,uint32_t width,uint32_t height) {
  if(!count || !instances || !width || !height)return 0;
  uint64_t primitives;
  switch(topology) {
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:primitives=count/3;break;
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
  case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:primitives=count>2 ? count-2 : 0;break;
  case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:primitives=count/2;break;
  case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:primitives=count ? count-1 : 0;break;
  case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:primitives=count;break;
  default:return UINT64_MAX;
  }
  const uint64_t factors[]={instances,width,height};
  for(uint64_t factor : factors) {
    if(factor && primitives>UINT64_MAX/factor)return UINT64_MAX;
    primitives*=factor;
  }
  return primitives;
}
inline bool reserve_query_counter_coverage(uint64_t &reserved,uint64_t bound) {
  if(bound>UINT32_MAX || reserved>UINT32_MAX-bound)return false;
  reserved+=bound;return true;
}
} // namespace mgr::vulkan
