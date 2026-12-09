#pragma once
#include "game_abi.h"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace mgr::vulkan {
struct GameD3dxCallbacks {
  void *user = nullptr;
  uint32_t (*allocate_low)(void *, size_t) = nullptr;
  uint32_t (*make_object)(void *, uint32_t kind, uint32_t id) = nullptr;
  int32_t (*dispatch)(void *, MgrGraphicsCall &) = nullptr;
  void (*free_low)(void *, uint32_t) = nullptr;
};
class GameD3dx {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  explicit GameD3dx(GameD3dxCallbacks callbacks);
  ~GameD3dx();
  static bool try_pure_math(MgrGraphicsCall &call);
  bool dispatch(MgrGraphicsCall &call);
  void release(uint32_t id);
};
} // namespace mgr::vulkan
