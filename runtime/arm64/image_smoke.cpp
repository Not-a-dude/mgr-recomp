#include "pe_image.h"

#include <cstdio>
#include <stdexcept>

using mgr::arm64::GuestMemory;
using mgr::arm64::GuestPermission;
using mgr::arm64::PeImage;

namespace {

void require(bool condition, const char *message) {
  if (!condition) throw std::runtime_error(message);
}

void check_memory() {
  GuestMemory memory;
  const auto writable = GuestPermission::Read | GuestPermission::Write;
  memory.map_zeroed(0x10000, 4096, writable);
  memory.write<uint32_t>(0x10001, 0x78563412);
  require(memory.read<uint32_t>(0x10001) == 0x78563412, "Unaligned guest memory access");
  require(!memory.accessible(0xfffffffe, 4, GuestPermission::Read), "Wrapped guest access accepted");
  memory.protect(0x10000, 4096, GuestPermission::Read);
  bool rejected = false;
  try {
    memory.write<uint32_t>(0x10000, 1);
  } catch (const std::runtime_error &) {
    rejected = true;
  }
  require(rejected, "Write to protected guest memory accepted");
  memory.unmap(0x10000, 4096);
  memory.map_zeroed(0x10000, 4096, GuestPermission::Read);
  require(memory.read<uint32_t>(0x10001) == 0, "Guest memory remapping retained previous contents");
}

void check_game(const char *path) {
  check_memory();
  GuestMemory memory;
  const auto image = PeImage::load(path, memory);
  require(image.image_base() == 0x400000 && image.entry_point() == 0xfdeb47,
            "Unexpected game entry point or preferred base");
  require(image.sections().size() == 6 && image.imports().size() == 247,
            "Unexpected game sections or import metadata");
  require(image.tls().present && image.tls().template_size == 12 && image.tls().callbacks.empty(),
            "Unexpected game TLS metadata");
  require(memory.read<uint32_t>(0x136ce71) == 0x225a43c, "Original PE absolute reference");
  require(memory.read<uint32_t>(0x225a43c) == 0, "Game data zero-fill");
  require(memory.accessible(0x136ce70, 6, GuestPermission::Execute), "Code execution permission");
  require(!memory.accessible(0x136ce70, 6, GuestPermission::Write), "Writable game code");
  require(memory.accessible(0x225a43c, 4, GuestPermission::Write), "Data write permission");
  bool rejected = false;
  try {
    PeImage::load(path, memory);
  } catch (const std::runtime_error &) {
    rejected = true;
  }
  require(rejected && memory.read<uint32_t>(0x136ce71) == 0x225a43c,
            "Overlapping image load modified the existing image");

  constexpr uint32_t relocated_base = 0x40000000;
  constexpr uint32_t delta = relocated_base - 0x400000;
  const auto rebased = PeImage::load(path, memory, relocated_base);
  require(rebased.entry_point() == image.entry_point() + delta, "Relocated PE entry point");
  require(memory.read<uint32_t>(0x136ce71 + delta) == 0x225a43c + delta,
            "Relocated PE absolute reference");
  require(rebased.tls().template_address == image.tls().template_address + delta &&
              rebased.tls().index_address == image.tls().index_address + delta,
            "Relocated TLS addresses");
  require(rebased.imports().size() == image.imports().size(), "Relocated import count");
  for (size_t i = 0; i < image.imports().size(); ++i) {
    const auto &first = image.imports()[i];
    const auto &second = rebased.imports()[i];
    require(first.module == second.module && first.name == second.name &&
                first.ordinal == second.ordinal && first.by_ordinal == second.by_ordinal &&
                first.delay_load == second.delay_load && second.iat_address == first.iat_address + delta,
              "Relocated import identity or IAT address");
  }
  std::printf("game sections=%zu imports=%zu tls_bytes=%u tls_callbacks=%zu preferred_and_rebased=passed\n",
                image.sections().size(), image.imports().size(), image.tls().template_size,
                image.tls().callbacks.size());
}

void check_fixture(const char *path, const char *digest, bool expect_valid, uint32_t base) {
  GuestMemory memory;
  PeImage image;
  try {
    image = PeImage::load(path, memory, base, digest);
  } catch (const std::exception &) {
    if (expect_valid) throw;
    const uint32_t image_base = base ? base : 0x400000;
    require(!memory.accessible(image_base, 4096, GuestPermission::None),
              "Rejected image retained a guest mapping");
    memory.map_zeroed(image_base, 0x3000, GuestPermission::Read);
    std::puts("fixture rejected and mapping rollback verified");
    return;
  }
  require(expect_valid, "Malformed fixture was accepted");
  const uint32_t loaded = image.image_base();
  require(image.entry_point() == loaded + 0x1000 && image.sections().size() == 2,
            "Fixture image metadata");
  require(memory.read<uint32_t>(loaded + 0x1001) == loaded + 0x2250 &&
              memory.read<uint32_t>(loaded + 0x2250) == 0,
            "Fixture relocation and zero-fill");
  const auto &imports = image.imports();
  require(imports.size() == 3, "Fixture import count");
  require(imports[0].module == "sample.dll" && imports[0].name == "NamedCall" &&
              !imports[0].by_ordinal && !imports[0].delay_load &&
              imports[0].iat_address == loaded + 0x20a0,
            "Named import metadata");
  require(imports[1].module == "sample.dll" && imports[1].by_ordinal &&
              imports[1].ordinal == 11 && imports[1].iat_address == loaded + 0x20a4,
            "Ordinal import metadata");
  require(imports[2].module == "late.dll" && imports[2].name == "LateCall" &&
              imports[2].delay_load && imports[2].iat_address == loaded + 0x21a0,
            "Delay import metadata");
  const auto &tls = image.tls();
  require(tls.present && tls.template_address == loaded + 0x20f0 &&
              tls.template_size == 4 && tls.zero_fill == 8 && tls.index_address == loaded + 0x20f4 &&
              tls.alignment == 4 && tls.callbacks.size() == 1 && tls.callbacks[0] == loaded + 0x1000,
            "TLS template, alignment and callback metadata");
  require(memory.read<uint32_t>(tls.template_address) == 0x01020304, "TLS template data");
  std::puts("fixture named_ordinal_delay_imports_tls_relocations=passed");
}

}  // namespace

int main(int argc, char **argv) {
  try {
    if (argc == 2) check_game(argv[1]);
    else if (argc == 6 && std::string(argv[1]) == "--fixture") {
      const bool valid = std::string(argv[4]) == "valid";
      const auto base = static_cast<uint32_t>(std::stoul(argv[5], nullptr, 0));
      check_fixture(argv[2], argv[3], valid, base);
    } else {
      std::fprintf(stderr, "Usage: image_smoke GAME_EXE or --fixture FILE SHA256 valid|invalid BASE\n");
      return 2;
    }
  } catch (const std::exception &error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
