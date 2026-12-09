// Compile-only native Vulkan shader audit. No windows, images, draws or
// submits.
#include "backend.h"
#include "render_graph.h"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

using namespace mgr::vulkan;
using Json = nlohmann::json;
namespace {
std::string sha256(std::span<const uint32_t> code) {
  const auto bytes = std::as_bytes(code);
  std::vector<uint8_t> data(bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i)
    data[i] = std::to_integer<uint8_t>(bytes[i]);
  uint64_t length = uint64_t(data.size()) * 8;
  data.push_back(0x80);
  while (data.size() % 64 != 56)
    data.push_back(0);
  for (int shift = 56; shift >= 0; shift -= 8)
    data.push_back(uint8_t(length >> shift));
  constexpr uint32_t k[] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  std::array<uint32_t, 8> hash{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  for (size_t block = 0; block < data.size(); block += 64) {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16; ++i)
      for (size_t j = 0; j < 4; ++j)
        w[i] = (w[i] << 8) | data[block + 4 * i + j];
    for (size_t i = 16; i < 64; ++i) {
      uint32_t s0 =
          std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 =
          std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = hash;
    for (size_t i = 0; i < 64; ++i) {
      uint32_t s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      uint32_t t1 = h + s1 + ((e & f) ^ (~e & g)) + k[i] + w[i];
      uint32_t s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
      uint32_t t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    std::array<uint32_t, 8> end{a, b, c, d, e, f, g, h};
    for (size_t i = 0; i < 8; ++i)
      hash[i] += end[i];
  }
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (uint32_t word : hash)
    out << std::setw(8) << word;
  return out.str();
}
std::vector<uint32_t> read_spirv(const std::filesystem::path &path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  auto length = file.tellg();
  if (length < 20 || length > 64 * 1024 * 1024 || uint64_t(length) % 4)
    throw std::runtime_error("Invalid SPIR-V size: " + path.string());
  std::vector<uint32_t> words(size_t(length) / 4);
  file.seekg(0);
  file.read(reinterpret_cast<char *>(words.data()), length);
  if (!file || words[0] != 0x07230203)
    throw std::runtime_error("Invalid SPIR-V file: " + path.string());
  return words;
}
std::set<uint32_t> locations(std::span<const uint32_t> code, uint32_t storage) {
  std::map<uint32_t, uint32_t> decorated;
  std::set<uint32_t> variables, result;
  for (size_t i = 5; i < code.size();) {
    uint32_t count = code[i] >> 16, op = code[i] & 65535;
    if (!count || count > code.size() - i)
      throw std::runtime_error("Malformed SPIR-V instruction");
    if (op == 71 && count == 4 && code[i + 2] == 30)
      decorated[code[i + 1]] = code[i + 3]; // OpDecorate Location.
    if (op == 59 && count >= 4 && code[i + 3] == storage)
      variables.insert(code[i + 2]); // OpVariable result ID.
    i += count;
  }
  for (uint32_t id : variables)
    if (decorated.contains(id))
      result.insert(decorated.at(id));
  return result;
}
VkSampleCountFlagBits samples(uint32_t n) {
  if (n != 1 && n != 2 && n != 4 && n != 8 && n != 16)
    throw std::runtime_error("Unsupported sample count");
  return static_cast<VkSampleCountFlagBits>(n);
}
std::filesystem::path shader_path(const Json &pair, const char *stage,
                                  const std::filesystem::path &root) {
  const auto &item = pair.at(stage);
  std::filesystem::path path = item.is_string()
                                   ? item.get<std::string>()
                                   : item.at("path").get<std::string>();
  return path.is_absolute() ? path : root / path;
}
struct PipelineHandles {
  Device &device;
  VkRenderPass pass = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  ~PipelineHandles() {
    if (pipeline)
      device.vk.DestroyPipeline(device.handle, pipeline, nullptr);
    if (pass)
      device.vk.DestroyRenderPass(device.handle, pass, nullptr);
  }
};
void compile(Device &device, const ShaderLayout &layout, const Json &pair,
             const std::filesystem::path &root, uint32_t override_samples,
             uint32_t override_colors) {
  auto vs_path = shader_path(pair, "vs", root),
       ps_path = shader_path(pair, "ps", root);
  auto vs = read_spirv(vs_path), ps = read_spirv(ps_path);
  auto vs_hash = sha256(vs), ps_hash = sha256(ps);
  for (const char *stage : {"vs", "ps"}) {
    std::string key = std::string(stage) + "_sha256";
    const auto &actual = std::string(stage) == "vs" ? vs_hash : ps_hash;
    if (pair.contains(key) && pair.at(key).get<std::string>() != actual)
      throw std::runtime_error("SPIR-V hash mismatch: " + key);
  }
  auto reflected_inputs = locations(vs, 1), outputs = locations(ps, 3);
  std::set<uint32_t> inputs;
  if (pair.contains("inputs")) {
    for (const auto &input : pair.at("inputs")) {
      uint32_t location = input.is_number_unsigned()
                              ? input.get<uint32_t>()
                              : input.at("location").get<uint32_t>();
      if (!inputs.insert(location).second)
        throw std::runtime_error("Duplicate vertex input location");
    }
  } else
    inputs = reflected_inputs;
  for (uint32_t location : reflected_inputs)
    if (!inputs.contains(location))
      throw std::runtime_error("Manifest misses actual vertex input location");
  uint32_t color_count =
      override_colors ? override_colors : pair.value("color_count", 4u);
  uint32_t required_colors = outputs.empty() ? 0 : *outputs.rbegin() + 1;
  if (!color_count ||
      color_count > device.caps.properties.limits.maxColorAttachments ||
      color_count < required_colors)
    throw std::runtime_error(
        "Color attachment count cannot cover fragment outputs");
  auto sample_count =
      samples(override_samples ? override_samples : pair.value("samples", 2u));
  if (!(device.caps.properties.limits.framebufferColorSampleCounts &
        sample_count) ||
      !(device.caps.properties.limits.framebufferDepthSampleCounts &
        sample_count))
    throw std::runtime_error(
        "Actual device does not support requested samples");
  VkFormat color_format = static_cast<VkFormat>(
      pair.value("color_format", uint32_t(VK_FORMAT_R8G8B8A8_UNORM)));
  VkFormat depth_format = static_cast<VkFormat>(
      pair.value("depth_format", uint32_t(VK_FORMAT_D24_UNORM_S8_UINT)));
  std::vector<Attachment> attachments;
  Pass pass;
  pass.name = "compile-only-shader-audit";
  for (uint32_t i = 0; i < color_count; ++i) {
    Attachment a;
    a.name = "audit-color";
    a.width = a.height = 1;
    a.samples = sample_count;
    a.format = color_format;
    a.load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    pass.colors.push_back(attachments.size());
    attachments.push_back(a);
  }
  Attachment depth;
  depth.name = "audit-depth";
  depth.width = depth.height = 1;
  depth.samples = sample_count;
  depth.format = depth_format;
  depth.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
  pass.depth = attachments.size();
  attachments.push_back(depth);
  auto graph = compile_render_graph(attachments, {pass});
  PipelineHandles handles{device};
  check(create_render_pass(device.handle, device.vk.CreateRenderPass2,
                           graph.groups[0], &handles.pass),
        "create_render_pass(shader audit)");
  PipelineSpec spec;
  spec.layout = layout.handle;
  spec.render_pass = handles.pass;
  spec.samples = sample_count;
  spec.vertex = vs;
  spec.fragment = ps;
  for(const auto &value : pair.value("specializations",Json::array()))
    spec.fragment_specialization.push_back({value.at("id").get<uint32_t>(),value.at("value").get<uint32_t>()});
  spec.depth_test = pair.value("depth_test", true);
  spec.depth_write = pair.value("depth_write", true);
  spec.depth_compare = VK_COMPARE_OP_LESS_OR_EQUAL;
  spec.blend.resize(color_count);
  for (auto &blend : spec.blend)
    blend.colorWriteMask = 15;
  uint32_t offset = 0;
  for (uint32_t location : inputs) {
    if (location >= device.caps.properties.limits.maxVertexInputAttributes)
      throw std::runtime_error("Vertex input location exceeds device limit");
    spec.attributes.push_back(
        {location, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offset});
    offset += 16;
  }
  if (offset)
    spec.bindings.push_back({0, offset, VK_VERTEX_INPUT_RATE_VERTEX});
  std::string label = pair.value("label", vs_path.filename().string() + " + " +
                                              ps_path.filename().string());
  Json identity{
      {"label", label},
      {"vs_spirv_sha256", vs_hash},
      {"ps_spirv_sha256", ps_hash},
      {"vs_input_sha256", pair.value("vs_input_sha256", std::string())},
      {"ps_input_sha256", pair.value("ps_input_sha256", std::string())},
      {"samples", uint32_t(sample_count)},
      {"color_count", color_count},
      {"required_ps_colors", required_colors},
      {"vs_input_locations", inputs}};
  std::cout << "[MGR SHADER AUDIT BEG] " << identity.dump() << std::endl;
  std::fflush(nullptr);
  handles.pipeline = device.create_pipeline(spec);
  std::fflush(nullptr);
  std::cout << "[MGR SHADER AUDIT END] " << identity.dump() << std::endl;
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc < 2)
      throw std::runtime_error("Usage: mgr_vulkan_shader_audit manifest.json "
                               "[--samples N] [--colors N]");
    uint32_t sample_override = 0, color_override = 0;
    for (int i = 2; i < argc; ++i) {
      std::string option = argv[i];
      if (i + 1 >= argc)
        throw std::runtime_error("Missing option value");
      uint32_t value = std::stoul(argv[++i]);
      if (option == "--samples")
        sample_override = value;
      else if (option == "--colors")
        color_override = value;
      else
        throw std::runtime_error("Unknown option: " + option);
    }
    std::filesystem::path manifest_path = std::filesystem::absolute(argv[1]);
    std::ifstream input(manifest_path);
    if (!input)
      throw std::runtime_error("Cannot read manifest");
    Json manifest;
    input >> manifest;
    const auto &pairs = manifest.is_array() ? manifest : manifest.at("pairs");
    if (!pairs.is_array() || pairs.empty())
      throw std::runtime_error("Manifest needs nonempty pairs array");
    Device device;
    auto layout = device.create_shader_layout();
    std::cout << "[MGR SHADER AUDIT DEVICE] " << device.describe_json()
              << std::endl;
    size_t failures = 0;
    for (const auto &pair : pairs) {
      try {
        compile(device, layout, pair, manifest_path.parent_path(),
                sample_override, color_override);
      } catch (const std::exception &e) {
        ++failures;
        std::cerr << "[MGR SHADER AUDIT ERROR] "
                  << Json{{"label", pair.value("label", std::string())},
                          {"error", e.what()}}
                         .dump()
                  << std::endl;
      }
    }
    std::cout << "[MGR SHADER AUDIT COMPLETE] "
              << Json{{"pairs", pairs.size()},
                      {"failures", failures},
                      {"draws", 0},
                      {"submissions", 0},
                      {"windows", 0}}
                     .dump()
              << std::endl;
    return failures ? 2 : 0;
  } catch (const std::exception &e) {
    std::cerr << "[MGR SHADER AUDIT FATAL] " << e.what() << std::endl;
    return 1;
  }
}
