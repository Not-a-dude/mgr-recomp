#include "backend.h"
#include <cassert>
#include <iostream>
#include <vector>
using namespace mgr::vulkan;
int main() {
  using Modes=std::vector<VkPresentModeKHR>;
  const Modes all{VK_PRESENT_MODE_FIFO_KHR,VK_PRESENT_MODE_IMMEDIATE_KHR,VK_PRESENT_MODE_MAILBOX_KHR};
  assert(select_present_mode(all,false)==VK_PRESENT_MODE_MAILBOX_KHR);
  assert(select_present_mode(all,true)==VK_PRESENT_MODE_FIFO_KHR);
  const Modes immediate{VK_PRESENT_MODE_FIFO_RELAXED_KHR,VK_PRESENT_MODE_IMMEDIATE_KHR,VK_PRESENT_MODE_FIFO_KHR};
  assert(select_present_mode(immediate,false)==VK_PRESENT_MODE_IMMEDIATE_KHR);
  assert(select_present_mode(immediate,true)==VK_PRESENT_MODE_FIFO_KHR);
  const Modes fifo{VK_PRESENT_MODE_FIFO_RELAXED_KHR,VK_PRESENT_MODE_FIFO_KHR};
  assert(select_present_mode(fifo,false)==VK_PRESENT_MODE_FIFO_KHR);
  assert(select_present_mode(fifo,true)==VK_PRESENT_MODE_FIFO_KHR);
  const Modes permutation{VK_PRESENT_MODE_MAILBOX_KHR,VK_PRESENT_MODE_FIFO_KHR,VK_PRESENT_MODE_IMMEDIATE_KHR};
  assert(select_present_mode(permutation,false)==VK_PRESENT_MODE_MAILBOX_KHR);
  assert(select_present_mode(permutation,true)==VK_PRESENT_MODE_FIFO_KHR);
  for(const Modes &absent:{Modes{},Modes{VK_PRESENT_MODE_FIFO_RELAXED_KHR}}) {
    bool rejected=false;
    try {(void)select_present_mode(absent,false);}catch(const std::invalid_argument &){rejected=true;}
    assert(rejected);
  }
  std::cout<<"Present mode: supported MAILBOX > IMMEDIATE > FIFO without vsync; "
             "vsync always FIFO; unsupported fallback rejected: PASS\n";
}
