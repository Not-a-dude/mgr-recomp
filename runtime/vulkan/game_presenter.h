#pragma once
#include "backend.h"
#include <memory>
namespace mgr::vulkan {
struct PresenterStats {
  bool sampled = false, instrumented = false, recreated = false;
  uint64_t frame = 0;
  double prior_fence_ms = 0, acquire_ms = 0, record_ms = 0;
  double submit_ms = 0, queue_present_ms = 0, recreate_ms = 0, total_ms = 0;
  VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
  uint32_t image_count = 0;
  VkResult acquire_status = VK_SUCCESS, present_status = VK_SUCCESS;
};
class GamePresenter {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  explicit GamePresenter(Device &);
  ~GamePresenter();
  void window(uint32_t xid, uint32_t hwnd, uint32_t width, uint32_t height);
  void resize(uint32_t width, uint32_t height);
  // Instrumentation state comes from the owning renderer's exact frame.
  void present(const Image &, bool instrumented = false);
  PresenterStats last_stats() const;
  uint64_t frames() const;
};
} // namespace mgr::vulkan
