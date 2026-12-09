// Native Wine Unix-library entry point. The PE32 facade and AOT fast path share
// identical packets; no D3D/DXVK/WineD3D library is linked or called here.
#include "game_abi.h"
#include "game_d3dx.h"
#include "game_presenter.h"
#include "game_renderer.h"
#include "low_memory.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <signal.h>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>

using namespace mgr::vulkan;
namespace {
template <class T> T *guest(uint32_t p) {
  return reinterpret_cast<T *>(static_cast<uintptr_t>(p));
}
std::string hash(std::span<const std::byte> bytes) {
  using Function =
      unsigned char *(*)(const unsigned char *, size_t, unsigned char *);
  static void *library = dlopen("libcrypto.so.3", RTLD_NOW | RTLD_LOCAL);
  static auto sha =
      library ? reinterpret_cast<Function>(dlsym(library, "SHA256")) : nullptr;
  if (!sha)
    throw std::runtime_error(
        "Native SHA256 unavailable in installed libcrypto.so.3");
  std::array<unsigned char, 32> digest{};
  sha(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size(),
      digest.data());
  constexpr char digits[] = "0123456789abcdef";
  std::string out;
  for (auto b : digest) {
    out += digits[b >> 4];
    out += digits[b & 15];
  }
  return out;
}
struct Host {
  std::recursive_timed_mutex lock;
  std::atomic<long> owner_tid{0};
  std::atomic<uint32_t> owner_kind{0}, owner_method{0};
  std::atomic<uint64_t> lock_wait_ns{0}, lock_contended{0};
  uint64_t present_samples = 0;
  LowMemory low;
  std::array<uint32_t, 32> vtables{};
  std::unordered_map<uint32_t, MgrGraphicsGate> gates;
  std::unordered_map<uint32_t, uint32_t> objects;
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> identities;
  std::unique_ptr<Device> device;
  std::unique_ptr<GamePresenter> presenter;
  std::unique_ptr<NativeGameRenderer> renderer;
  std::unique_ptr<GameD3dx> d3dx;
  nlohmann::json shaders;
  std::unordered_map<std::string, GameShader> shader_cache;
  bool float_controls_checked = false, float32_preserve_special = false;
  uint64_t calls = 0, unknown = 0;
  std::array<std::array<uint64_t, 128>, 32> counts{};
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> overflow_counts;
  std::string shader_root;
  uint64_t &count_slot(uint32_t kind, uint32_t method) {
    if (kind < counts.size() && method < counts[kind].size())
      return counts[kind][method];
    return overflow_counts[{kind, method}];
  }
  Host() {
    const char *root = std::getenv("MGR_NATIVE_SHADER_DIR");
    shader_root = root ? root : "";
    if (!shader_root.empty()) {
      std::ifstream file(shader_root + "/manifest.json");
      if (file)
        file >> shaders;
    }
    GameD3dxCallbacks callbacks{};
    callbacks.user = this;
    callbacks.allocate_low = [](void *p, size_t n) {
      return static_cast<Host *>(p)->low.allocate(n);
    };
    callbacks.free_low = [](void *p, uint32_t address) {
      static_cast<Host *>(p)->free_low(address);
    };
    callbacks.make_object = [](void *p, uint32_t k, uint32_t id) {
      return static_cast<Host *>(p)->make_object(k, id);
    };
    callbacks.dispatch = [](void *p, MgrGraphicsCall &c) {
      return static_cast<Host *>(p)->dispatch(c);
    };
    d3dx = std::make_unique<GameD3dx>(callbacks);
    std::fprintf(stderr,
                 "[MGR native Vulkan] Unix dispatcher initialized pid=%d; "
                 "DXVK/WineD3D path absent\n",
                 getpid());
  }
  uint32_t make_object(uint32_t kind, uint32_t id) {
    if (kind >= vtables.size() || !vtables[kind])
      throw std::runtime_error("Missing guest vtable kind=" +
                               std::to_string(kind));
    if (auto old = identities.find({kind, id});
        old != identities.end() && objects.contains(old->second)) {
      auto *object = guest<MgrGraphicsObject>(old->second);
      if (object->refs) {
        ++object->refs;
        return old->second;
      }
    }
    uint32_t p = low.allocate(sizeof(MgrGraphicsObject));
    *guest<MgrGraphicsObject>(p) = {vtables[kind], 1, kind, id};
    objects[p] = kind;
    identities[{kind, id}] = p;
    return p;
  }
  void free_low(uint32_t p) {
    if (auto it = objects.find(p); it != objects.end()) {
      auto *object = guest<MgrGraphicsObject>(p);
      auto identity = identities.find({object->kind, object->id});
      if (identity != identities.end() && identity->second == p)
        identities.erase(identity);
      objects.erase(it);
    }
    low.release(p);
  }
  GameShader shader(std::span<const std::byte> code, bool alpha) {
    auto key = hash(code);
    auto cache_key = key + (alpha ? ":alpha" : ":base");
    if (auto it = shader_cache.find(cache_key); it != shader_cache.end())
      return it->second;
    if (shaders.is_null() || !shaders.contains(key))
      throw std::runtime_error("Missing precompiled game shader " + key);
    const auto &record = shaders.at(key);
    GameShader output;
    output.debug_label = record.at("name").get<std::string>() + ":" + key;
    bool vertex = record.at("stage") == "vert";
    std::string filename = record.at("file");
    if (alpha && !vertex && record.value("missing_color0", false))
      throw std::runtime_error("Alpha test shader lacks original oC0");
    std::ifstream file(shader_root + "/" + filename,
                       std::ios::binary | std::ios::ate);
    auto size = file.tellg();
    if (size < 20 || size % 4)
      throw std::runtime_error("Invalid native SPIR-V file " + filename);
    output.spirv.resize(size_t(size) / 4);
    file.seekg(0);
    file.read(reinterpret_cast<char *>(output.spirv.data()), size);
    if (!file)
      throw std::runtime_error("Truncated native SPIR-V " + filename);
    if(record.contains("spirv_sha256") &&
       hash({reinterpret_cast<const std::byte *>(output.spirv.data()),output.spirv.size()*sizeof(uint32_t)})!=record.at("spirv_sha256").get<std::string>())
      throw std::runtime_error("Native SPIR-V identity mismatch " + filename);
    const bool force_fp32_half_skip =
        key == "856dce43bcd26dcc426ac1eb74b650a619b2bb207bca979f45b00a8891e49ca9" ||
        key == "04eb778e43e91e254c37fc13fa796056f08cb57be96b2fd5ba7621585fc28bcb";
    const bool skip_chain_half =
        force_fp32_half_skip ||
        key == "e2d07404f4d4cd91f7dd2b6af07f281048a6f278724cd00add55f96fd1729c8e";
    if (!vertex && !force_fp32_half_skip && device && device->caps.float16 &&
        record.contains("rgb_half_file")) {
      try {
        if ((record.value("rgb_half_abi",0u)!=1 && record.value("rgb_half_abi",0u)!=2) ||
            record.at("rgb_half_canonical_sha256").get<std::string>()!=key ||
            record.value("writes_depth",false))
          throw std::runtime_error("Invalid RGB half stage/identity/ABI");
        auto name=record.at("rgb_half_file").get<std::string>();
        if (name.empty() || name.find('/')!=std::string::npos ||
            name.find("..")!=std::string::npos)
          throw std::runtime_error("Invalid RGB half filename");
        std::ifstream variant_file(shader_root+"/"+name,std::ios::binary|std::ios::ate);
        auto bytes=variant_file.tellg();
        if (bytes<20 || bytes%4)throw std::runtime_error("Invalid RGB half module size");
        std::vector<uint32_t> variant(size_t(bytes)/4);
        variant_file.seekg(0);
        variant_file.read(reinterpret_cast<char *>(variant.data()),bytes);
        if (!variant_file || variant[0]!=0x07230203 ||
            hash({reinterpret_cast<const std::byte *>(variant.data()),size_t(bytes)})!=
                record.at("rgb_half_spirv_sha256").get<std::string>())
          throw std::runtime_error("RGB half module identity mismatch");
        output.spirv=std::move(variant);
        std::fprintf(stderr,"[MGR native RGB half] %s instructions=%u highp_coordinates=1 highp_alpha=1\n",
            key.c_str(),record.at("rgb_half_instructions").get<uint32_t>());
      } catch (const std::exception &error) {
        std::fprintf(stderr,"[MGR native RGB half fallback] %s: %s\n",key.c_str(),error.what());
      }
    }
    if (!vertex && !force_fp32_half_skip && !alpha && device && device->caps.float16 && record.contains("rgba_half_file")) {
      try {
        if (record.value("rgba_half_abi",0u)!=3 || record.value("writes_depth",false) ||
            record.at("rgba_half_canonical_sha256").get<std::string>()!=key)
          throw std::runtime_error("Invalid RGBA half stage/identity/ABI");
        auto name=record.at("rgba_half_file").get<std::string>();
        if (name.empty() || name.find('/')!=std::string::npos || name.find("..")!=std::string::npos)
          throw std::runtime_error("Invalid RGBA half filename");
        std::ifstream variant_file(shader_root+"/"+name,std::ios::binary|std::ios::ate);
        auto bytes=variant_file.tellg();
        if(bytes<20 || bytes%4)throw std::runtime_error("Invalid RGBA half module size");
        std::vector<uint32_t> variant(size_t(bytes)/4);
        variant_file.seekg(0);variant_file.read(reinterpret_cast<char *>(variant.data()),bytes);
        if(!variant_file || variant[0]!=0x07230203 ||
            hash({reinterpret_cast<const std::byte *>(variant.data()),size_t(bytes)})!=
                record.at("rgba_half_spirv_sha256").get<std::string>())
          throw std::runtime_error("RGBA half module identity mismatch");
        output.spirv=std::move(variant);
        std::fprintf(stderr,"[MGR native RGBA half] %s instructions=%u highp_coordinates=1 alpha_test_fp32_guard=1\n",
            key.c_str(),record.at("rgba_half_instructions").get<uint32_t>());
      } catch(const std::exception &error) {
        std::fprintf(stderr,"[MGR native RGBA half fallback] %s: %s\n",key.c_str(),error.what());
      }
    }
    if (!vertex && !skip_chain_half && device && device->caps.float16 && record.contains("chain_half_file")) {
      try {
        if(record.value("chain_half_abi",0u)!=6 || record.value("writes_depth",false) ||
            record.at("chain_half_canonical_sha256").get<std::string>()!=key)
          throw std::runtime_error("Invalid color chain stage/identity/ABI");
        auto name=record.at("chain_half_file").get<std::string>();
        if(name.empty() || name.find('/')!=std::string::npos || name.find("..")!=std::string::npos)
          throw std::runtime_error("Invalid color chain filename");
        std::ifstream variant_file(shader_root+"/"+name,std::ios::binary|std::ios::ate);
        auto bytes=variant_file.tellg();
        if(bytes<20 || bytes%4)throw std::runtime_error("Invalid color chain module size");
        std::vector<uint32_t> variant(size_t(bytes)/4);
        variant_file.seekg(0);variant_file.read(reinterpret_cast<char *>(variant.data()),bytes);
        if(!variant_file || variant[0]!=0x07230203 ||
            hash({reinterpret_cast<const std::byte *>(variant.data()),size_t(bytes)})!=
                record.at("chain_half_spirv_sha256").get<std::string>())
          throw std::runtime_error("Color chain module identity mismatch");
        output.spirv=std::move(variant);
        std::fprintf(stderr,"[MGR native color chain] %s instructions=%u highp_coordinates=1 highp_alpha=1 old_policy_spec=401\n",
            key.c_str(),record.at("chain_half_instructions").get<uint32_t>());
      } catch(const std::exception &error) {
        std::fprintf(stderr,"[MGR native color chain fallback] %s: %s\n",key.c_str(),error.what());
      }
    }
    for (const auto &input : record.at("inputs"))
      output.inputs.push_back({input.at("usage").get<uint8_t>(),
                               input.at("index").get<uint8_t>(),
                               input.at("location").get<uint32_t>()});
    output.sampler_mask = record.value("sampler_mask", 0u);
    if(record.contains("sampler_dimensions"))
      for(const auto &[slot,value]:record.at("sampler_dimensions").items()) {
        auto index=std::stoul(slot);
        if(index>=output.sampler_dimensions.size())
          throw std::runtime_error("Shader sampler dimension index exceeds stage ABI");
        auto dimension=value.get<std::string>();
        output.sampler_dimensions[index]=dimension=="2d"?1:dimension=="cube"?2:0;
      }
    output.discard = record.value("discard", false);
    output.writes_depth = record.value("writes_depth", false);
    output.alpha_variant = !vertex;
    output.color0_output = !vertex && record.value("color0_output", false);
    if (!vertex && !alpha && record.contains("query_counter_file")) {
      try {
        const auto input=record.at("query_counter_input_sha256").get<std::string>();
        if (record.value("query_counter_abi",0u)!=2 || record.value("query_counter_banks",0u)!=32 ||
            record.at("query_counter_canonical_sha256").get<std::string>()!=key ||
            input.size()!=64 || !std::all_of(input.begin(),input.end(),[](char c) {
              return (c>='0' && c<='9') || (c>='a' && c<='f');
            }) || output.discard || output.writes_depth)
          throw std::runtime_error("Invalid query counter stage/identity/coverage ABI");
        auto name=record.at("query_counter_file").get<std::string>();
        if (name.empty() || name.find('/')!=std::string::npos || name.find("..")!=std::string::npos)
          throw std::runtime_error("Invalid query counter filename");
        std::ifstream variant_file(shader_root+"/"+name,std::ios::binary|std::ios::ate);
        auto bytes=variant_file.tellg();
        if (bytes<20 || bytes%4)throw std::runtime_error("Invalid query counter module size");
        std::vector<uint32_t> variant(size_t(bytes)/4);
        variant_file.seekg(0);
        variant_file.read(reinterpret_cast<char *>(variant.data()),bytes);
        if (!variant_file || variant[0]!=0x07230203 ||
            hash({reinterpret_cast<const std::byte *>(variant.data()),size_t(bytes)})!=
                record.at("query_counter_spirv_sha256").get<std::string>())
          throw std::runtime_error("Query counter module identity mismatch");
        output.query_counter_spirv=std::move(variant);
        std::fprintf(stderr,"[MGR native query counter] %s words=%zu fp32=1\n",
            key.c_str(),output.query_counter_spirv.size());
      } catch (const std::exception &error) {
        std::fprintf(stderr,"[MGR native query counter fallback] %s: %s\n",key.c_str(),error.what());
      }
    }
    if (record.contains("point_sprite_file")) {
      static constexpr std::string_view point_input =
          "e2d07404f4d4cd91f7dd2b6af07f281048a6f278724cd00add55f96fd1729c8e";
      if (vertex || record.value("point_sprite_abi", 0u) != 1 ||
          record.at("point_sprite_input_sha256").get<std::string>() != point_input ||
          record.at("point_sprite_canonical_sha256").get<std::string>() != key ||
          key != point_input || record.value("point_sprite_texcoord_mask", 0u) != 1 ||
          record.value("point_sprite_coord_origin", std::string()) != "upper-left")
        throw std::runtime_error("Invalid point-sprite shader stage/input/coordinate ABI");
      auto name = record.at("point_sprite_file").get<std::string>();
      if (name.empty() || name.find('/') != std::string::npos ||
          name.find("..") != std::string::npos)
        throw std::runtime_error("Invalid point-sprite SPIR-V filename");
      std::ifstream variant_file(shader_root + "/" + name,
                                std::ios::binary | std::ios::ate);
      auto bytes = variant_file.tellg();
      if (bytes < 20 || bytes % 4)
        throw std::runtime_error("Invalid point-sprite SPIR-V size");
      std::vector<uint32_t> variant(size_t(bytes) / 4);
      variant_file.seekg(0);
      variant_file.read(reinterpret_cast<char *>(variant.data()), bytes);
      if (!variant_file || variant[0] != 0x07230203 ||
          hash({reinterpret_cast<const std::byte *>(variant.data()), size_t(bytes)}) !=
              record.at("point_sprite_spirv_sha256").get<std::string>())
        throw std::runtime_error("Point-sprite SPIR-V identity mismatch");
      output.point_sprite_spirv = std::move(variant);
      std::fprintf(stderr, "[MGR native point-sprite variant] %s words=%zu origin=upper-left\n",
                   key.c_str(), output.point_sprite_spirv.size());
    }
    if (vertex && record.contains("ubo_override_file")) {
      try {
        const auto input = record.at("ubo_override_input_sha256").get<std::string>();
        if (record.at("ubo_override_abi").get<uint32_t>() != 1 ||
            record.at("ubo_override_canonical_sha256").get<std::string>() != key ||
            input.size() != 64 ||
            !std::all_of(input.begin(), input.end(), [](char c) {
              return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }))
          throw std::runtime_error("Invalid DEF overlay stage/ABI/input identity");
        // Independently recover the last definition of every float DEF from
        // the actual shader passed by the game, rather than trusting metadata.
        std::map<uint32_t, std::array<uint32_t, 4>> definitions;
        auto word = [&](size_t index) {
          uint32_t value;
          if (index >= code.size() / 4)
            throw std::runtime_error("Truncated DEF instruction");
          std::memcpy(&value, code.data() + index * 4, 4);
          return value;
        };
        if (code.size() % 4 || word(0) != 0xfffe0300)
          throw std::runtime_error("DEF overlay requires actual VS3 bytecode");
        bool relative_float_source = false, ended = false;
        for (size_t pos = 1; pos < code.size() / 4;) {
          auto token = word(pos), opcode = token & 65535;
          if (opcode == 65535) {
            ended = pos + 1 == code.size() / 4;
            break;
          }
          auto length = opcode == 65534 ? (token >> 16) & 32767
                                       : (token >> 24) & 15;
          if (pos + length + 1 > code.size() / 4)
            throw std::runtime_error("Invalid shader instruction extent");
          if (opcode == 81) {
            auto dest = word(pos + 1);
            auto type = ((dest >> 28) & 7) | ((dest >> 8) & 24);
            if (length != 5 || type != 2 || (dest & 2047) >= 256)
              throw std::runtime_error("Invalid float DEF bank");
            definitions[dest & 2047] = {word(pos + 2), word(pos + 3),
                                         word(pos + 4), word(pos + 5)};
          } else if (opcode != 65534 && opcode != 31 && opcode != 47 &&
                     opcode != 48) {
            // Decode operand roles, not arbitrary words: DEF/DEFI literals and
            // DCL semantic tokens can have the relative/float bit pattern too.
            // Match the frontend's supported SM3 operand shapes. Every source
            // relative token is followed by its address-register token.
            unsigned destinations = 0, sources = 0;
            switch (opcode) {
            case 0: case 28: case 29: case 39: case 42: case 43: case 44:
              break;
            case 1: case 6: case 7: case 14: case 15: case 16: case 19:
            case 35: case 36: case 37: case 46: case 91: case 92:
              destinations = 1; sources = 1; break;
            case 2: case 3: case 5: case 8: case 9: case 10: case 11:
            case 12: case 13: case 17: case 20: case 21: case 22: case 23:
            case 24: case 32: case 33: case 66: case 94: case 95:
              destinations = 1; sources = 2; break;
            case 4: case 18: case 34: case 88: case 90:
              destinations = 1; sources = 3; break;
            case 25: case 30: case 38: case 40: case 96:
              sources = 1; break;
            case 26: case 27: case 41: case 45:
              sources = 2; break;
            case 65: destinations = 1; break;
            case 93: destinations = 1; sources = 4; break;
            default:
              throw std::runtime_error("Unsupported DEF overlay SM3 opcode");
            }
            if (token & (0x10000000u | 0x40000000u))
              throw std::runtime_error("Predicated/coissued DEF overlay instruction");
            size_t cursor = pos + 1, end = pos + length + 1;
            for (unsigned operand = 0; operand < destinations + sources;
                 ++operand) {
              if (cursor >= end)
                throw std::runtime_error("Missing DEF overlay operand");
              auto reg = word(cursor++);
              auto type = ((reg >> 28) & 7) | ((reg >> 8) & 24);
              if (!(reg & 0x80000000u))
                throw std::runtime_error("Invalid DEF overlay operand marker");
              if (reg & 0x2000) {
                if (operand < destinations || type != 2 || cursor >= end)
                  throw std::runtime_error("Invalid relative DEF overlay source");
                auto address = word(cursor++);
                auto address_type = ((address >> 28) & 7) | ((address >> 8) & 24);
                if (!(address & 0x80000000u) || (address & 0x2000) ||
                    address_type != 3 || (address & 2047) != 0)
                  throw std::runtime_error("Invalid DEF overlay address register");
                relative_float_source = true;
              }
            }
            if (cursor != end)
              throw std::runtime_error("Unconsumed DEF overlay operands");
          }
          pos += length + 1;
        }
        if (!ended || !relative_float_source)
          throw std::runtime_error("DEF overlay needs complete VS3 and relative float source");
        std::vector<GameShader::FloatDefinition> overrides;
        for (const auto &definition : record.at("float_defs")) {
          uint32_t index = definition.at("register").get<uint32_t>();
          std::array<uint32_t, 4> bits{};
          const auto &json_bits = definition.at("bits");
          if (json_bits.size() != 4 || !definitions.contains(index))
            throw std::runtime_error("Invalid DEF overlay register/size");
          for (size_t i = 0; i < bits.size(); ++i) {
            if (!json_bits[i].is_number_unsigned() ||
                json_bits[i].get<uint64_t>() > UINT32_MAX)
              throw std::runtime_error("Invalid DEF overlay literal bits");
            bits[i] = json_bits[i].get<uint32_t>();
          }
          if (bits != definitions.at(index))
            throw std::runtime_error("DEF overlay differs from actual shader");
          overrides.push_back({index, bits});
          definitions.erase(index);
        }
        if (!definitions.empty() || overrides.empty())
          throw std::runtime_error("Incomplete DEF overlay map");
        auto name = record.at("ubo_override_file").get<std::string>();
        if (name.empty() || name.find('/') != std::string::npos ||
            name.find("..") != std::string::npos)
          throw std::runtime_error("Invalid DEF overlay filename");
        std::ifstream variant_file(shader_root + "/" + name,
                                   std::ios::binary | std::ios::ate);
        auto bytes = variant_file.tellg();
        if (bytes < 20 || bytes % 4)
          throw std::runtime_error("Invalid DEF overlay SPIR-V size");
        std::vector<uint32_t> variant(size_t(bytes) / 4);
        variant_file.seekg(0);
        variant_file.read(reinterpret_cast<char *>(variant.data()), bytes);
        if (!variant_file || variant[0] != 0x07230203 ||
            hash({reinterpret_cast<const std::byte *>(variant.data()), size_t(bytes)}) !=
                record.at("ubo_override_spirv_sha256").get<std::string>())
          throw std::runtime_error("DEF overlay SPIR-V identity mismatch");
        output.ubo_override_spirv = std::move(variant);
        output.float_defs = std::move(overrides);
        std::fprintf(stderr, "[MGR native DEF-overlay variant] %s defs=%zu\n",
                     key.c_str(), output.float_defs.size());
      } catch (const std::exception &error) {
        std::fprintf(stderr, "[MGR native DEF-overlay fallback] %s: %s\n",
                     key.c_str(), error.what());
      }
    }
    if(!vertex && record.contains("uniform_texture_file")) {
      if(record.value("uniform_texture_spec_abi",0)!=1)
        throw std::runtime_error("Unknown uniform-texture specialization ABI");
      if(record.value("uniform_float32_preserve_special",false)) {
        if(!float_controls_checked) {
          VkPhysicalDeviceFloatControlsProperties controls{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES};
          VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
          properties.pNext=&controls;
          if(!device)throw std::runtime_error("Float controls queried before native device");
          device->vk.GetPhysicalDeviceProperties2(device->physical,&properties);
          float32_preserve_special=controls.shaderSignedZeroInfNanPreserveFloat32;
          float_controls_checked=true;
        }
        if(!float32_preserve_special) {
          std::fprintf(stderr,"[MGR native uniform-texture fallback] %s: FP32 special-value preservation unavailable\n",key.c_str());
          shader_cache.emplace(cache_key,output);
          return output;
        }
      }
      auto variant_name=record.at("uniform_texture_file").get<std::string>();
      std::ifstream variant_file(shader_root+"/"+variant_name,std::ios::binary|std::ios::ate);
      auto variant_bytes=variant_file.tellg();
      if(variant_bytes<20 || variant_bytes%4)
        throw std::runtime_error("Invalid uniform-texture SPIR-V "+variant_name);
      output.uniform_texture_spirv.resize(size_t(variant_bytes)/4);
      variant_file.seekg(0);
      variant_file.read(reinterpret_cast<char *>(output.uniform_texture_spirv.data()),variant_bytes);
      if(!variant_file || hash({reinterpret_cast<const std::byte *>(output.uniform_texture_spirv.data()),size_t(variant_bytes)})!=record.at("uniform_texture_spirv_sha256").get<std::string>())
        throw std::runtime_error("Uniform-texture SPIR-V identity mismatch "+variant_name);
      output.uniform_texture_sampler_mask=record.at("uniform_texture_sampler_mask").get<uint32_t>();
      if(output.uniform_texture_sampler_mask & ~output.sampler_mask)
        throw std::runtime_error("Uniform-texture variant exceeds original sampler mask");
      std::fprintf(stderr,"[MGR native uniform-texture variant] %s mask=%04x preserve_fp32_special=%u\n",key.c_str(),output.uniform_texture_sampler_mask,record.value("uniform_float32_preserve_special",false)?1:0);
    }
    if (!alpha && record.contains("fused_shadow_file")) {
      try {
        if (record.value("fused_shadow_abi",0u)!=1u ||
            record.at("fused_shadow_input_sha256").get<std::string>()!=key ||
            (key!="04eb778e43e91e254c37fc13fa796056f08cb57be96b2fd5ba7621585fc28bcb" &&
             key!="beceb1b1e61498570c796b55d9097cee60a47b7b9a8426cda0f45e85e25a27df"))
          throw std::runtime_error("Invalid fused shadow ABI/input identity");
        auto name=record.at("fused_shadow_file").get<std::string>();
        if(name.empty()||name.find('/')!=std::string::npos||name.find("..")!=std::string::npos)
          throw std::runtime_error("Invalid fused shadow filename");
        std::ifstream input(shader_root+"/"+name,std::ios::binary|std::ios::ate);
        auto bytes=input.tellg();
        if(bytes<20||bytes>1024*1024||bytes%4)throw std::runtime_error("Invalid fused shadow module size");
        std::vector<uint32_t> module(size_t(bytes)/4);input.seekg(0);
        input.read(reinterpret_cast<char*>(module.data()),bytes);
        if(!input||module[0]!=0x07230203||
            hash({reinterpret_cast<const std::byte*>(module.data()),size_t(bytes)})!=record.at("fused_shadow_spirv_sha256").get<std::string>())
          throw std::runtime_error("Fused shadow module identity mismatch");
        output.fused_shadow_spirv=std::move(module);
      }catch(const std::exception &error){
        std::fprintf(stderr,"[MGR fused shadow fallback] %s: %s\n",key.c_str(),error.what());
      }
    }
    std::fprintf(stderr, "[MGR native shader] %s %s %zu words\n", key.c_str(),
                 vertex ? "VS" : "PS", output.spirv.size());
    shader_cache.emplace(cache_key, output);
    return output;
  }
  void ensure_renderer() {
    if (renderer)
      return;
    DeviceOptions options;
    options.presentation = true;
    options.device_name = "Turnip";
    options.instance_extensions = {"VK_KHR_xlib_surface"};
    device = std::make_unique<Device>(options);
    presenter = std::make_unique<GamePresenter>(*device);
    GameCallbacks callbacks;
    callbacks.allocate_low = [this](size_t n) { return low.allocate(n); };
    callbacks.free_low = [this](uint32_t p) { free_low(p); };
    callbacks.make_object = [this](uint32_t k, uint32_t id) {
      return make_object(k, id);
    };
    callbacks.shader = [this](std::span<const std::byte> code, bool alpha) {
      return shader(code, alpha);
    };
    callbacks.resize = [this](uint32_t w, uint32_t h) {
      presenter->resize(w, h);
    };
    callbacks.present_mode = [this](const Image &source, bool instrumented) {
      presenter->present(source, instrumented);
    };
    renderer =
        std::make_unique<NativeGameRenderer>(*device, std::move(callbacks));
    std::fprintf(stderr,
                 "[MGR native Vulkan] selected %s api=%u native ARM64; "
                 "original game rendering only\n",
                 device->caps.properties.deviceName,
                 device->caps.properties.apiVersion);
  }
  bool qi_allowed(uint32_t kind, const uint8_t *iid) {
    static constexpr uint8_t unknown_guid[16] = {0,    0, 0, 0, 0, 0, 0, 0,
                                                 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    if (!std::memcmp(iid, unknown_guid, 16))
      return true;
    // Interface GUIDs are defined by the public D3D9/D3DX COM ABI.
    struct Guid {
      uint32_t a;
      uint16_t b, c;
      uint8_t d[8];
    };
    static constexpr std::array<Guid, 15> ids = {
        {{},
         {0x81bdcbca,
          0x64d4,
          0x426d,
          {0xae, 0x8d, 0xad, 1, 0x47, 0xf4, 0x27, 0x5c}},
         {0xd0223b96,
          0xbf7a,
          0x43fd,
          {0x92, 0xbd, 0xa4, 0x3b, 0xd, 0x82, 0xb9, 0xeb}},
         {0x85c31227,
          0x3de5,
          0x4f00,
          {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}},
         {0xfff32f81,
          0xd953,
          0x473a,
          {0x92, 0x23, 0x93, 0xd6, 0x52, 0xab, 0xa9, 0x3f}},
         {0x0cfbaf3a,
          0x9ff6,
          0x429a,
          {0x99, 0xb3, 0xa2, 0x79, 0x6a, 0xf8, 0xb8, 0x9b}},
         {0xb64bb1b5,
          0xfd70,
          0x4df6,
          {0xbf, 0x91, 0x19, 0xd0, 0xa1, 0x24, 0x55, 0xe3}},
         {0x7c9dd65e,
          0xd3f7,
          0x4529,
          {0xac, 0xee, 0x78, 0x58, 0x30, 0xac, 0xde, 0x35}},
         {0xefc5557e,
          0x6265,
          0x4613,
          {0x8a, 0x94, 0x43, 0x85, 0x78, 0x89, 0xeb, 0x36}},
         {0x6d3bdbdc,
          0x5b02,
          0x4415,
          {0xb8, 0x52, 0xce, 0x5e, 0x8b, 0xcc, 0xb2, 0x89}},
         {0xdd13c59c,
          0x36fa,
          0x4098,
          {0xa8, 0xfb, 0xc7, 0xed, 0x39, 0xdc, 0x85, 0x46}},
         {0xd9771460,
          0xa695,
          0x4f26,
          {0xbb, 0xd3, 0x27, 0xb8, 0x40, 0xb5, 0x41, 0xcc}},
         {0xb07c4fe5,
          0x310d,
          0x4ba8,
          {0xa2, 0x3c, 0x4f, 0x0f, 0x20, 0x6f, 0x21, 0x8b}},
         {0x794950f2,
          0xadfc,
          0x458a,
          {0x90, 0x5e, 0x10, 0xa1, 0x0b, 0x0b, 0x50, 0x3b}},
         {0xab3c758f,
          0x093e,
          0x4356,
          {0xb7, 0x62, 0x4d, 0xb1, 0x8f, 0x1b, 0x3a, 1}}}};
    if (kind < ids.size() && !std::memcmp(iid, &ids[kind], 16))
      return true;
    static constexpr Guid resource = {
        0x05eec05d,
        0x8f7d,
        0x4362,
        {0xb9, 0x99, 0xd1, 0xba, 0xf3, 0x57, 0xc7, 4}};
    static constexpr Guid texture = {
        0x580ca87e,
        0x1d3c,
        0x4d54,
        {0x99, 0x1d, 0xb7, 0xd3, 0xe3, 0xc2, 0x98, 0xce}};
    static constexpr Guid buffer = {
        0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0xd, 0x98, 0x9c, 0x3a, 1, 2}};
    if (kind >= 3 && kind <= 7 && !std::memcmp(iid, &resource, 16))
      return true;
    if ((kind == 3 || kind == 4) && !std::memcmp(iid, &texture, 16))
      return true;
    if (kind == 14 && !std::memcmp(iid, &buffer, 16))
      return true;
    return false;
  }
  int32_t dispatch(MgrGraphicsCall &c) {
    if (c.version != MGR_GRAPHICS_ABI || c.argc > MGR_GRAPHICS_MAX_ARGS)
      return c.result = int32_t(0x80070057);
    ++calls;
    ++count_slot(c.kind, c.method);
    if (c.kind == MGR_GFX_CONTROL) {
      switch (c.method) {
      case 0:
        return c.result = 0;
      case 1: {
        auto *g = guest<const MgrGraphicsGate>(c.args[0]);
        if (c.args[1] > 4096)
          throw std::runtime_error("Excessive native gate count");
        for (uint32_t i = 0; i < c.args[1]; ++i)
          gates[g[i].pc] = g[i];
        std::fprintf(stderr, "[MGR native gates] registered=%u total=%zu\n",
                     c.args[1], gates.size());
        return c.result = 0;
      }
      case 3: {
        ensure_renderer();
        uint32_t w = c.args[2], h = c.args[3];
        if (const char *v = std::getenv("MGR_NATIVE_WIDTH"))
          w = std::stoul(v);
        if (const char *v = std::getenv("MGR_NATIVE_HEIGHT"))
          h = std::stoul(v);
        presenter->window(c.args[0], c.args[1], w, h);
        return c.result = 0;
      }
      case 4:
        if (c.args[0] == 14)
          d3dx->release(c.args[1]);
        else if (renderer)
          renderer->release(c.args[0], c.args[1]);
        return c.result = 0;
      case 5:
        return c.result = make_object(c.args[0], 0);
      case 6:
        if (c.args[0] >= vtables.size())
          throw std::runtime_error("Invalid vtable kind");
        vtables[c.args[0]] = c.args[1];
        return c.result = 0;
      default:
        throw std::runtime_error("Unknown native graphics control");
      }
    }
    if (c.kind != MGR_GFX_D3DX && c.method <= 2) {
      auto it = objects.find(c.args[0]);
      if (it == objects.end() || it->second != c.kind)
        return c.result = int32_t(0x8876086c);
      auto *object = guest<MgrGraphicsObject>(c.args[0]);
      if (c.method == 0) {
        if (!c.args[2])
          return c.result = int32_t(0x80004003);
        *guest<uint32_t>(c.args[2]) = 0;
        if (!c.args[1] || !qi_allowed(c.kind, guest<uint8_t>(c.args[1])))
          return c.result = int32_t(0x80004002);
        ++object->refs;
        *guest<uint32_t>(c.args[2]) = c.args[0];
        return c.result = 0;
      }
      if (c.method == 1)
        return c.result = ++object->refs;
      if (!object->refs)
        return c.result = 0;
      uint32_t refs = --object->refs;
      if (!refs) {
        if (c.kind == 14)
          d3dx->release(object->id);
        else if (renderer)
          renderer->release(c.kind, object->id);
        free_low(c.args[0]);
      }
      return c.result = refs;
    }
    if (c.kind == MGR_GFX_D3DX || c.kind == MGR_GFX_CONSTANTTABLE) {
      if (d3dx->dispatch(c)) {
        // These four exports return HRESULT; other D3DX/CTAB slots may return
        // opaque handles whose high bit is valid and must not mean failure.
        if(c.kind == MGR_GFX_D3DX && c.result < 0 &&
           (c.method == 4 || c.method == 19 || c.method == 20 || c.method == 21)) {
          std::fprintf(stderr,"[MGR native D3DX failure] method=%u result=%08x args=%08x,%08x,%08x,%08x\n",
                       c.method,uint32_t(c.result),c.args[0],c.args[1],c.args[2],c.args[3]);
          if((c.method == 4 || c.method == 19) && c.args[1] && c.args[2]>=128) {
            const auto *header=guest<uint32_t>(c.args[1]);
            std::fprintf(stderr,"[MGR native DDS header] size=%u magic=%08x extent=%ux%u mips=%u flags=%08x fourcc=%08x bits=%u masks=%08x,%08x,%08x,%08x caps=%08x,%08x\n",
                         c.args[2],header[0],header[4],header[3],header[7],header[20],header[21],header[22],
                         header[23],header[24],header[25],header[26],header[27],header[28]);
          }
        }
        return c.result;
      }
    }
    ensure_renderer();
    if (c.kind == MGR_GFX_D3D9 && c.method == 16 && c.args[5]) {
      auto *pp = guest<uint32_t>(c.args[5]);
      if (const char *v = std::getenv("MGR_NATIVE_WIDTH"))
        pp[0] = std::stoul(v);
      if (const char *v = std::getenv("MGR_NATIVE_HEIGHT"))
        pp[1] = std::stoul(v);
    }
    c.result = renderer->dispatch(c);
    if (c.result == int32_t(0x80004001)) {
      auto count = count_slot(c.kind, c.method);
      if (count <= 3)
        std::fprintf(
            stderr,
            "[MGR native UNSUPPORTED] kind=%u slot=%u argc=%u this=%08x\n",
            c.kind, c.method, c.argc, c.args[0]);
      ++unknown;
    }
    return c.result;
  }
};
Host &host();
static Host *g_host_ptr = nullptr;
static struct sigaction g_old_sigsegv{};
static struct sigaction g_old_sigbus{};
static struct sigaction g_old_sigill{};
static struct sigaction g_old_sigfpe{};

static void mgr_signal_chain(int sig, siginfo_t *info, void *uctx) {
  if (g_host_ptr && g_host_ptr->owner_tid.load(std::memory_order_relaxed) ==
                        static_cast<long>(gettid())) {
    void *pc = nullptr;
#if defined(__aarch64__)
    if (uctx)
      pc = reinterpret_cast<void *>(
          static_cast<ucontext_t *>(uctx)->uc_mcontext.pc);
#endif
    Dl_info dli{};
    uintptr_t off = 0;
    if (pc && dladdr(pc, &dli) && dli.dli_fbase)
      off = uintptr_t(pc) - uintptr_t(dli.dli_fbase);
    char buf[256];
    int n = std::snprintf(
        buf, sizeof(buf),
        "[MGR native SIGNAL] sig=%d tid=%ld kind=%u method=%u addr=%p pc=%p off=0x%lx lib=%s\n",
        sig, static_cast<long>(gettid()),
        g_host_ptr->owner_kind.load(std::memory_order_relaxed),
        g_host_ptr->owner_method.load(std::memory_order_relaxed),
        info ? info->si_addr : nullptr, pc, static_cast<unsigned long>(off),
        dli.dli_fname ? dli.dli_fname : "?");
    if (n > 0)
      (void)!write(STDERR_FILENO, buf, size_t(n));
  }
  const struct sigaction *old = sig == SIGSEGV  ? &g_old_sigsegv
                                : sig == SIGBUS ? &g_old_sigbus
                                : sig == SIGILL ? &g_old_sigill
                                                : &g_old_sigfpe;
  if (old->sa_flags & SA_SIGINFO) {
    if (old->sa_sigaction)
      old->sa_sigaction(sig, info, uctx);
  } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
    old->sa_handler(sig);
  } else {
    signal(sig, SIG_DFL);
    raise(sig);
  }
}

static void install_signal_chain() {
  static bool installed = false;
  if (installed)
    return;
  installed = true;
  auto hook = [](int sig, struct sigaction *old) {
    struct sigaction sa{};
    sa.sa_sigaction = mgr_signal_chain;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, old);
  };
  hook(SIGSEGV, &g_old_sigsegv);
  hook(SIGBUS, &g_old_sigbus);
  hook(SIGILL, &g_old_sigill);
  hook(SIGFPE, &g_old_sigfpe);
}

Host &host() {
  static auto *instance = [] {
    auto *p = new Host;
    g_host_ptr = p;
    install_signal_chain();
    return p;
  }();
  return *instance;
}
int32_t entry(void *pointer) {
  auto *call = static_cast<MgrGraphicsCall *>(pointer);
  if (!call)
    return int32_t(0xc000000d);
  try {
    if (call->version == MGR_GRAPHICS_ABI &&
        call->argc <= MGR_GRAPHICS_MAX_ARGS &&
        call->kind == MGR_GFX_D3DX &&
        GameD3dx::try_pure_math(*call)) {
      call->flags = 0;
      return 0;
    }
    auto &h = host();
    thread_local const long self_tid = static_cast<long>(gettid());
    std::unique_lock<std::recursive_timed_mutex> guard(h.lock, std::defer_lock);
    if (!guard.try_lock()) {
      const auto wait_begin = std::chrono::steady_clock::now();
      if (!guard.try_lock_for(std::chrono::seconds(3))) {
        std::fprintf(stderr,
                     "[MGR native DEADLOCK] cur_tid=%ld owner_tid=%ld kind=%u method=%u\n",
                     self_tid, h.owner_tid.load(),
                     h.owner_kind.load(), h.owner_method.load());
        std::fflush(stderr);
        guard.lock();
      }
      const auto waited_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - wait_begin)
                                 .count();
      if (waited_ns > 0)
        h.lock_wait_ns.fetch_add(uint64_t(waited_ns), std::memory_order_relaxed);
      h.lock_contended.fetch_add(1, std::memory_order_relaxed);
    }
    struct OwnerScope {
      Host &h;
      long prev_tid;
      uint32_t prev_kind, prev_method;
      OwnerScope(Host &host_ref, long tid, uint32_t k, uint32_t m)
          : h(host_ref), prev_tid(h.owner_tid.load(std::memory_order_relaxed)),
            prev_kind(h.owner_kind.load(std::memory_order_relaxed)),
            prev_method(h.owner_method.load(std::memory_order_relaxed)) {
        h.owner_tid.store(tid, std::memory_order_relaxed);
        h.owner_kind.store(k, std::memory_order_relaxed);
        h.owner_method.store(m, std::memory_order_relaxed);
      }
      ~OwnerScope() {
        h.owner_tid.store(prev_tid, std::memory_order_relaxed);
        h.owner_kind.store(prev_kind, std::memory_order_relaxed);
        h.owner_method.store(prev_method, std::memory_order_relaxed);
      }
    } owner_scope(h, self_tid, call->kind, call->method);
    auto epoch = h.low.epoch;
    call->flags = 0;
    h.dispatch(*call);
    if (call->kind == MGR_GFX_DEVICE && call->method == 17) {
      if (++h.present_samples % 120 == 0) {
        const uint64_t wait_ns = h.lock_wait_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t contended = h.lock_contended.exchange(0, std::memory_order_relaxed);
        std::fprintf(stderr,
                     "[MGR Vulkan H_LOCK] present_sample=%llu h_lock_wait_ms=%.3f contended=%llu\n",
                     static_cast<unsigned long long>(h.present_samples),
                     double(wait_ns) / 1e6,
                     static_cast<unsigned long long>(contended));
      }
    }
    if (epoch != h.low.epoch)
      call->flags |= MGR_GFX_MAPPING_CHANGED;
    return 0;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "[MGR native ERROR] kind=%u slot=%u: %s\n", call->kind,
                 call->method, e.what());
    call->result = int32_t(0x80004005);
    return 0;
  }
}
} // namespace
extern "C" {
using UnixEntry = int32_t (*)(void *);
__attribute__((visibility("default"))) UnixEntry __wine_unix_call_funcs[] = {
    entry};
__attribute__((
    visibility("default"))) UnixEntry __wine_unix_call_wow64_funcs[] = {entry};
__attribute__((visibility("default"))) int32_t
mgr_graphics_native_call(MgrGraphicsCall *call) {
  entry(call);
  return call->result;
}
__attribute__((visibility("default"))) int
mgr_graphics_find_gate(uint32_t pc, MgrGraphicsGate *gate) {
  auto &h = host();
  std::lock_guard guard(h.lock);
  auto it = h.gates.find(pc);
  if (it == h.gates.end())
    return 0;
  *gate = it->second;
  return 1;
}
}
