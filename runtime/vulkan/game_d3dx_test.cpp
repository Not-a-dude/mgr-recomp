#include "game_d3dx.h"
#include "low_memory.h"
#include <bit>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sys/mman.h>
#include <vector>
using namespace mgr::vulkan;
namespace {
template <class T> T *p(uint32_t v) {
  return reinterpret_cast<T *>(uintptr_t(v));
}
struct Fixture {
  uint32_t base = 0, next = 0;
  std::vector<uint32_t> upload;
  uint32_t upload_slot = 0, upload_reg = 0;
  std::vector<uint32_t> texture_levels, texture_pitches;
  uint32_t texture_width = 0, texture_height = 0, texture_format = 0;
  LowMemory owned_low;
  size_t allocated_bytes = 0, released_bytes = 0, releases = 0;
  bool fail_object = false;
  Fixture() {
    owned_low.limit = owned_low.cursor + 1024 * 1024 + 4096;
    void *v = mmap(nullptr, 4 * 1024 * 1024, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    assert(v != MAP_FAILED && uintptr_t(v) <= UINT32_MAX);
    base = uintptr_t(v);
  }
  ~Fixture() {
    for (const auto &[address, size] : owned_low.blocks)
      munmap(address, size);
    munmap(p<void>(base), 4 * 1024 * 1024);
  }
  uint32_t alloc(size_t n) {
    uint32_t v = base + next;
    next += (n + 15) & ~15u;
    assert(next < 4 * 1024 * 1024);
    return v;
  }
  static uint32_t allocate(void *u, size_t n) {
    auto &f = *static_cast<Fixture *>(u);
    const auto address = f.owned_low.allocate(n);
    f.allocated_bytes += f.owned_low.live.at(address);
    return address;
  }
  static void release(void *u, uint32_t address) {
    auto &f = *static_cast<Fixture *>(u);
    assert(f.owned_low.live.contains(address)); // catches double/wrong frees
    f.released_bytes += f.owned_low.live.at(address);
    ++f.releases;
    f.owned_low.release(address);
  }
  size_t live_bytes() const {
    size_t bytes = 0;
    for (const auto &[address, size] : owned_low.live) {
      (void)address;
      bytes += size;
    }
    return bytes;
  }
  static uint32_t object(void *u, uint32_t kind, uint32_t id) {
    auto &f = *static_cast<Fixture *>(u);
    if (f.fail_object)
      return 0;
    uint32_t v = f.alloc(16);
    *p<MgrGraphicsObject>(v) = {0x1000, 1, kind, id};
    return v;
  }
  static int32_t dispatch(void *u, MgrGraphicsCall &c) {
    auto &f = *static_cast<Fixture *>(u);
    c.result = 0;
    if (c.kind == MGR_GFX_DEVICE && c.method == 94) {
      f.upload_slot = c.method;
      f.upload_reg = c.args[1];
      f.upload.assign(p<uint32_t>(c.args[2]),
                      p<uint32_t>(c.args[2]) + c.args[3] * 4);
      return 0;
    }
    if (c.kind == MGR_GFX_DEVICE && c.method == 23) {
      f.texture_width = c.args[1];
      f.texture_height = c.args[2];
      f.texture_format = c.args[5];
      *p<uint32_t>(c.args[7]) = object(u, MGR_GFX_TEXTURE, 1);
      f.texture_levels.assign(c.args[3], 0);
      f.texture_pitches.assign(c.args[3], 0);
      return 0;
    }
    if (c.kind == MGR_GFX_TEXTURE && c.method == 19) {
      uint32_t mip = c.args[1], w = std::max(1u, f.texture_width >> mip),
               h = std::max(1u, f.texture_height >> mip),
               pitch = f.texture_format == 22 ? (w * 4 + 15) & ~15u
                                              : (w + 3) / 4 * 8;
      uint32_t v = f.alloc(pitch * (f.texture_format == 22 ? h : (h + 3) / 4));
      f.texture_levels[mip] = v;
      f.texture_pitches[mip] = pitch;
      p<uint32_t>(c.args[2])[0] = pitch;
      p<uint32_t>(c.args[2])[1] = v;
      return 0;
    }
    if (c.kind == MGR_GFX_TEXTURE && c.method == 20)
      return 0;
    c.result = int32_t(0x8876086c);
    return c.result;
  }
};
MgrGraphicsCall call(uint32_t kind, uint32_t method,
                     std::initializer_list<uint32_t> a) {
  MgrGraphicsCall c{};
  c.version = 1;
  c.kind = kind;
  c.method = method;
  c.argc = a.size();
  std::copy(a.begin(), a.end(), c.args);
  return c;
}
void put32(uint32_t b, uint32_t offset, uint32_t value) {
  std::memcpy(p<uint8_t>(b) + offset, &value, 4);
}
void put16(uint32_t b, uint32_t offset, uint16_t value) {
  std::memcpy(p<uint8_t>(b) + offset, &value, 2);
}
} // namespace
int main() {
  Fixture f;
  const GameD3dxCallbacks callbacks{&f, Fixture::allocate, Fixture::object,
                                   Fixture::dispatch, Fixture::release};
  GameD3dx d(callbacks);
  uint32_t a = f.alloc(64), b = f.alloc(64), out = f.alloc(64),
           det = f.alloc(4);
  auto t = call(15, 10,
                {a, std::bit_cast<uint32_t>(2.f), std::bit_cast<uint32_t>(3.f),
                 std::bit_cast<uint32_t>(4.f)});
  assert(d.dispatch(t) && uint32_t(t.result) == a);
  auto inv = call(15, 22, {b, det, a});
  assert(d.dispatch(inv));
  assert(std::abs(*p<float>(det) - 1) < 1e-6);
  auto mul = call(15, 1, {out, a, b});
  assert(d.dispatch(mul));
  for (int i = 0; i < 16; ++i)
    assert(std::abs(p<float>(out)[i] - (i % 5 == 0 ? 1.f : 0.f)) < 1e-6);
  auto alias = call(15, 1, {a, a, b});
  assert(d.dispatch(alias));
  for (int i = 0; i < 16; ++i)
    assert(std::abs(p<float>(a)[i] - (i % 5 == 0 ? 1.f : 0.f)) < 1e-6);
  uint32_t shader = f.alloc(272), ctab = shader + 12, table_out = f.alloc(4);
  put32(shader, 0, 0xfffe0300);
  put32(shader, 4, (65u << 16) | 65534);
  put32(shader, 8, 0x42415443);
  put32(shader, 268, 65535);
  put32(ctab, 0, 28);
  put32(ctab, 4, 200);
  put32(ctab, 8, 0xfffe0300);
  put32(ctab, 12, 1);
  put32(ctab, 16, 28);
  put32(ctab, 24, 208);
  put32(ctab, 28, 180);
  put16(ctab, 32, 2);
  put16(ctab, 34, 2);
  put16(ctab, 36, 3);
  put32(ctab, 40, 64);
  put32(ctab, 44, 100);
  put16(ctab, 64, 3);
  put16(ctab, 66, 3);
  put16(ctab, 68, 4);
  put16(ctab, 70, 3);
  put16(ctab, 72, 1);
  std::memcpy(p<char>(ctab + 180), "matrix", 7);
  std::memcpy(p<char>(ctab + 200), "test", 5);
  std::memcpy(p<char>(ctab + 208), "vs_3_0", 7);
  for (int i = 0; i < 12; ++i)
    p<float>(ctab + 100)[i] = float(100 + i);
  auto create = call(15, 20, {shader, table_out});
  assert(d.dispatch(create) && create.result == 0);
  uint32_t shell = *p<uint32_t>(table_out);
  assert(shell);
  auto get = call(14, 8, {shell, 0, 0});
  assert(d.dispatch(get));
  uint32_t handle = get.result;
  assert(handle);
  uint32_t descriptor = f.alloc(48), count = f.alloc(4);
  *p<uint32_t>(count) = 1;
  auto desc = call(14, 6, {shell, handle, descriptor, count});
  assert(d.dispatch(desc) && desc.result == 0);
  assert(p<uint32_t>(descriptor)[2] == 2 && p<uint32_t>(descriptor)[3] == 3 &&
         p<uint32_t>(descriptor)[10] == 48);
  for (int i = 0; i < 16; ++i)
    p<float>(a)[i] = float(i + 1);
  auto set = call(14, 21, {shell, 0x1234, handle, a});
  assert(d.dispatch(set) && set.result == 0);
  assert(f.upload_slot == 94 && f.upload_reg == 2 && f.upload.size() == 12);
  for (int col = 0; col < 3; ++col)
    for (int row = 0; row < 4; ++row)
      assert(std::bit_cast<float>(f.upload[col * 4 + row]) ==
             float(row * 4 + col + 1));
  auto defaults = call(14, 11, {shell, 0x1234});
  assert(d.dispatch(defaults) && defaults.result == 0);
  for (int i = 0; i < 12; ++i)
    assert(std::bit_cast<float>(f.upload[i]) == float(100 + i));
  // Array element zero must remain distinguishable from the entire array.
  put16(ctab, 36, 6);
  put16(ctab, 72, 2);
  put32(ctab, 44, 0);
  auto array_create = call(15, 20, {shader, table_out});
  assert(d.dispatch(array_create) && array_create.result == 0);
  uint32_t array_shell = *p<uint32_t>(table_out);
  auto array_root = call(14, 8, {array_shell, 0, 0});
  assert(d.dispatch(array_root));
  auto element_zero =
      call(14, 10, {array_shell, uint32_t(array_root.result), 0});
  assert(d.dispatch(element_zero) && element_zero.result != array_root.result);
  auto array_desc = call(
      14, 6, {array_shell, uint32_t(element_zero.result), descriptor, count});
  assert(d.dispatch(array_desc) && array_desc.result == 0);
  assert(p<uint32_t>(descriptor)[3] == 3 && p<uint32_t>(descriptor)[8] == 1 &&
         p<uint32_t>(descriptor)[10] == 48);
  uint32_t image = f.alloc(168), texture_out = f.alloc(4), info = f.alloc(28);
  put32(image, 0, 0x20534444);
  put32(image, 4, 124);
  put32(image, 12, 8);
  put32(image, 16, 8);
  put32(image, 28, 2);
  put32(image, 76, 32);
  put32(image, 80, 4);
  put32(image, 84, 0x31545844);
  for (int i = 0; i < 40; ++i)
    p<uint8_t>(image + 128)[i] = uint8_t(i);
  auto texture =
      call(15, 4,
           {0x1234, image, 168, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, 0, 1,
            UINT32_MAX, UINT32_MAX, 0, info, 0, texture_out});
  assert(d.dispatch(texture) && texture.result == 0);
  assert(*p<uint32_t>(texture_out) && f.texture_format == 0x31545844 &&
         p<uint32_t>(info)[3] == 2);
  assert(std::memcmp(p<void>(f.texture_levels[0]), p<void>(image + 128), 32) ==
         0);
  assert(std::memcmp(p<void>(f.texture_levels[1]), p<void>(image + 160), 8) ==
         0);
  auto bad = texture;
  bad.args[2] = 160;
  assert(d.dispatch(bad) && bad.result < 0);
  // Real core.dtt/pre_texture.wtb uses BGR24. Odd-width/tiny mips are tightly
  // packed at the source, while the native lock may return a padded BGRA pitch.
  uint32_t rgb = f.alloc(149);
  put32(rgb, 0, 0x20534444);
  put32(rgb, 4, 124);
  put32(rgb, 12, 2);
  put32(rgb, 16, 3);
  put32(rgb, 28, 2);
  put32(rgb, 76, 32);
  put32(rgb, 80, 0x40);
  put32(rgb, 88, 24);
  put32(rgb, 92, 0x00ff0000);
  put32(rgb, 96, 0x0000ff00);
  put32(rgb, 100, 0x000000ff);
  for (uint32_t i = 0; i < 21; ++i)
    p<uint8_t>(rgb + 128)[i] = uint8_t(i);
  auto rgb_texture =
      call(15, 4,
           {0x1234, rgb, 149, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, 0, 1,
            UINT32_MAX, UINT32_MAX, 0, info, 0, texture_out});
  assert(d.dispatch(rgb_texture) && rgb_texture.result == 0);
  assert(f.texture_format == 22 && p<uint32_t>(info)[4] == 20 &&
         f.texture_pitches[0] == 16);
  for (uint32_t y = 0; y < 2; ++y)
    for (uint32_t x = 0; x < 3; ++x) {
      const auto *pixel = p<uint8_t>(f.texture_levels[0]) + y * 16 + x * 4;
      for (uint32_t c = 0; c < 3; ++c)
        assert(pixel[c] == y * 9 + x * 3 + c);
      assert(pixel[3] == 255);
    }
  const auto *last = p<uint8_t>(f.texture_levels[1]);
  assert(last[0] == 18 && last[1] == 19 && last[2] == 20 && last[3] == 255);
  // Lock-free stateless try_pure_math must succeed without a GameD3dx
  // instance for math slots and return false for stateful/texture/CTAB slots.
  auto pure_mul = call(MGR_GFX_D3DX, 1, {out, b, b});
  assert(GameD3dx::try_pure_math(pure_mul) &&
         uint32_t(pure_mul.result) == out);
  // b = translation(-2, -3, -4), so b * b = translation(-4, -6, -8).
  for (int i = 0; i < 16; ++i) {
    float expected = i == 12 ? -4.f : i == 13 ? -6.f : i == 14 ? -8.f
                     : (i % 5 == 0 ? 1.f : 0.f);
    assert(std::abs(p<float>(out)[i] - expected) < 1e-6);
  }
  for (uint32_t stateful : {4u, 19u, 20u, 21u}) {
    auto s = call(MGR_GFX_D3DX, stateful, {});
    assert(!GameD3dx::try_pure_math(s));
  }
  auto ctab_call = call(MGR_GFX_CONSTANTTABLE, 8, {});
  assert(!GameD3dx::try_pure_math(ctab_call));
  // Churn exceeds the entire bounded low arena if each 256-byte CTAB leaks.
  // Keep other tables alive to detect premature release or ownership moves.
  const size_t baseline = f.live_bytes(), releases_before = f.releases;
  const uint32_t churn_output = f.alloc(4);
  {
    GameD3dx churn(callbacks);
    auto keep_create = call(15, 20, {shader, churn_output});
    assert(churn.dispatch(keep_create) && keep_create.result == 0);
    const uint32_t keep_shell = *p<uint32_t>(churn_output);
    const uint32_t keep_id = p<MgrGraphicsObject>(keep_shell)->id;
    auto keep_get = call(14, 8, {keep_shell, 0, 0});
    assert(churn.dispatch(keep_get) && keep_get.result);
    const uint32_t keep_handle = keep_get.result;
    assert(f.live_bytes() == baseline + 256);
    for (unsigned iteration = 0; iteration < 8192; ++iteration) {
      auto next = call(15, 20, {shader, churn_output});
      assert(churn.dispatch(next) && next.result == 0);
      const uint32_t next_shell = *p<uint32_t>(churn_output);
      assert(f.live_bytes() == baseline + 512);
      const auto id = p<MgrGraphicsObject>(next_shell)->id;
      churn.release(id);
      assert(f.live_bytes() == baseline + 256);
      const auto free_count = f.releases;
      churn.release(id); // repeated public release must not free twice
      assert(f.releases == free_count);
      auto retained = call(14, 8, {keep_shell, 0, 0});
      assert(churn.dispatch(retained) && retained.result == int32_t(keep_handle));
    }
    assert(f.owned_low.blocks.size() == 1);
    assert(f.releases - releases_before == 8192);

    // These errors occur after CTAB allocation; neither may strand the copy.
    put32(ctab, 4, 256);
    auto malformed = call(15, 20, {shader, churn_output});
    assert(churn.dispatch(malformed) && malformed.result < 0 &&
           !*p<uint32_t>(churn_output));
    assert(f.live_bytes() == baseline + 256);
    put32(ctab, 4, 200);
    f.fail_object = true;
    auto no_shell = call(15, 20, {shader, churn_output});
    assert(churn.dispatch(no_shell) && no_shell.result < 0 &&
           !*p<uint32_t>(churn_output));
    f.fail_object = false;
    assert(f.live_bytes() == baseline + 256);
    assert(f.releases - releases_before == 8194);

    // Allocate the reusable scratch through a real constant upload, then let
    // destruction release both the still-live table and scratch exactly once.
    auto keep_upload = call(14, 21, {keep_shell, 0x1234, keep_handle, a});
    assert(churn.dispatch(keep_upload) && keep_upload.result == 0);
    assert(f.live_bytes() == baseline + 256 + 65536);
    (void)keep_id;
  }
  assert(f.live_bytes() == baseline);
  assert(f.releases - releases_before == 8196);
  assert(f.allocated_bytes - f.released_bytes == baseline);
  // The original two tables still provide their original reflection handles.
  auto retained_original = call(14, 8, {shell, 0, 0});
  assert(d.dispatch(retained_original) && retained_original.result == int32_t(handle));
  std::cout << "D3DX CTAB lifetime: 8192 create/release iterations in 1MiB, "
               "retained tables, malformed parse, zero shell, repeated release, "
               "destruction of table/scratch and exact byte accounting: PASS\n";
  std::cout << "native D3DX matrix alias/inverse, try_pure_math, CTAB column "
               "packing/defaults, DDS mip transport: PASS\n";
}
