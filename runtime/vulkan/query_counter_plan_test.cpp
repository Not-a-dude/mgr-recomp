#include "query_counter_plan.h"
#include <cassert>
using namespace mgr::vulkan;
int main() {
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,6,2,32,16)==2048);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,4,1,32,16)==1024);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,2,1,32,16)==0);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_LINE_LIST,5,1,32,16)==1024);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,3,1,32,16)==1024);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_POINT_LIST,2,1,32,16)==1024);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST,1,1,1,1)==UINT64_MAX);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_POINT_LIST,UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX)==UINT64_MAX);
  assert(query_coverage_bound(VK_PRIMITIVE_TOPOLOGY_POINT_LIST,UINT32_MAX,UINT32_MAX,UINT32_MAX,0)==0);
  uint64_t used=0;
  assert(reserve_query_counter_coverage(used,UINT32_MAX));
  assert(used==UINT32_MAX);
  assert(!reserve_query_counter_coverage(used,1));
  assert(used==UINT32_MAX);
  assert(reserve_query_counter_coverage(used,0));
  used=1;
  assert(!reserve_query_counter_coverage(used,UINT64_MAX));
  assert(used==1);
  assert(reserve_query_counter_coverage(used,UINT32_MAX-1));
}
