// Synthetic compiler/frontend integration. Optional explicit RenderDoc capture.
#include "legacy_state.h"
#include "renderer.h"
#include "renderdoc_capture.h"
#include <cmath>
#include <fstream>
#include <iostream>
using namespace mgr::vulkan;
namespace {
std::vector<uint32_t> read_spirv(const std::string &path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  auto size = f.tellg();
  if (size < 20 || uint64_t(size) % 4)
    throw std::runtime_error("Invalid synthetic SPIR-V " + path);
  std::vector<uint32_t> code(size_t(size) / 4);
  f.seekg(0);
  f.read(reinterpret_cast<char *>(code.data()), size);
  if (!f)
    throw std::runtime_error("SPIR-V read failed");
  return code;
}
template <class F> void rejects(F f) {
  bool rejected = false;
  try {
    f();
  } catch (const std::exception &) {
    rejected = true;
  }
  if (!rejected)
    throw std::runtime_error("Frontend accepted invalid operation");
}
struct UploadProbe {
  Device &device;
  PFN_vkCmdPipelineBarrier2 barrier;
  PFN_vkCmdCopyBufferToImage copy;
  PFN_vkQueueSubmit2 submit;
  PFN_vkWaitForFences wait;
  uint32_t barriers = 0, copies = 0, submits = 0, waits = 0;
  static inline UploadProbe *active = nullptr;
  static VKAPI_ATTR void VKAPI_CALL
  record_barrier(VkCommandBuffer command, const VkDependencyInfo *info) {
    ++active->barriers;
    active->barrier(command, info);
  }
  static VKAPI_ATTR void VKAPI_CALL record_copy(
      VkCommandBuffer command, VkBuffer buffer, VkImage image,
      VkImageLayout layout, uint32_t count, const VkBufferImageCopy *regions) {
    ++active->copies;
    active->copy(command, buffer, image, layout, count, regions);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL record_submit(VkQueue queue,
                                                      uint32_t count,
                                                      const VkSubmitInfo2 *info,
                                                      VkFence fence) {
    ++active->submits;
    return active->submit(queue, count, info, fence);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL record_wait(VkDevice device,
                                                    uint32_t count,
                                                    const VkFence *fences,
                                                    VkBool32 all,
                                                    uint64_t timeout) {
    ++active->waits;
    return active->wait(device, count, fences, all, timeout);
  }
  explicit UploadProbe(Device &d)
      : device(d), barrier(d.vk.CmdPipelineBarrier2),
        copy(d.vk.CmdCopyBufferToImage), submit(d.vk.QueueSubmit2),
        wait(d.vk.WaitForFences) {
    active = this;
    d.vk.CmdPipelineBarrier2 = record_barrier;
    d.vk.CmdCopyBufferToImage = record_copy;
    d.vk.QueueSubmit2 = record_submit;
    d.vk.WaitForFences = record_wait;
  }
  ~UploadProbe() {
    device.vk.CmdPipelineBarrier2 = barrier;
    device.vk.CmdCopyBufferToImage = copy;
    device.vk.QueueSubmit2 = submit;
    device.vk.WaitForFences = wait;
    active = nullptr;
  }
};
void run(Device &d, const std::string &directory, uint32_t alpha_compare = 0,
         uint32_t alpha_reference = 127, float left_alpha = .25f,
         bool batch_uploads = false) {
  std::unique_ptr<UploadProbe> probe;
  if (batch_uploads)
    probe = std::make_unique<UploadProbe>(d);
  constexpr uint32_t width = 32, height = 16;
  Renderer renderer(d);
  // Invented source SM3 is compiled by tools/vulkan/build_sm3_smoke.py.
  auto vs = read_spirv(directory + "/smoke.vert.spv"),
       ps = read_spirv(directory + "/smoke.frag.spv");
  struct Vertex {
    std::array<float, 4> position, uv;
  };
  const std::array<Vertex, 3> vertices = {{{{-1, -1, .5f, 1}, {0, 0, 0, 0}},
                                           {{3, -1, .5f, 1}, {2, 0, 0, 0}},
                                           {{-1, 3, .5f, 1}, {0, 2, 0, 0}}}};
  auto vertex = renderer.create_buffer(sizeof(vertices),
                                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                       std::as_bytes(std::span(vertices)));
  ImageSpec texture;
  texture.width = 1;
  texture.height = 1;
  texture.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  auto sampled = renderer.create_image(texture);
  VkBufferImageCopy upload{};
  upload.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  upload.imageExtent = {1, 1, 1};
  const std::array<uint8_t, 4> texel = {128, 255, 64, 255};
  rejects([&] {
    renderer.upload_image(sampled, std::as_bytes(std::span(texel)).first(3),
                          std::span(&upload, 1));
  });
  ResourceId sampled_second =
      batch_uploads ? renderer.create_image(texture) : sampled;
  auto no_transfer = texture;
  no_transfer.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  ResourceId invalid_usage =
      batch_uploads ? renderer.create_image(no_transfer) : 0;
  if (!batch_uploads)
    renderer.upload_image(sampled, std::as_bytes(std::span(texel)),
                          std::span(&upload, 1));
  VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampler_info.magFilter = VK_FILTER_NEAREST;
  sampler_info.minFilter = VK_FILTER_NEAREST;
  sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sampler_info.addressModeU = sampler_info.addressModeV =
      sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.maxLod = 0;
  auto sampler = renderer.create_sampler(sampler_info);
  ImageSpec target;
  target.width = width;
  target.height = height;
  target.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  auto output = renderer.create_image(target);
  Attachment attachment;
  attachment.name = "frontend-result";
  attachment.format = target.format;
  attachment.width = width;
  attachment.height = height;
  attachment.load = VK_ATTACHMENT_LOAD_OP_CLEAR;
  attachment.store = VK_ATTACHMENT_STORE_OP_STORE;
  attachment.external_output = true;
  attachment.final_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  Pass first;
  first.name = "left";
  first.colors = {0};
  Pass second = first;
  second.name = "right";
  PlannerOptions options;
  options.gmem_budget_hint_bytes = 524288;
  auto graph = compile_render_graph({attachment}, {first, second}, options);
  if (graph.groups.size() != 1 || graph.groups[0].subpasses.size() != 2)
    throw std::runtime_error("Expected two fused frontend subpasses");
  auto readback =
      d.create_buffer(width * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  auto batch = renderer.begin_batch(2);
  rejects([&] { renderer.destroy_image(sampled); });
  rejects([&] {
    renderer.write_buffer(vertex, 0, std::as_bytes(std::span(vertices)));
  });
  auto no_upload_commands = [&](auto operation) {
    auto before = std::array{probe->barriers, probe->copies, probe->submits,
                             probe->waits};
    rejects(operation);
    if (before != std::array{probe->barriers, probe->copies, probe->submits,
                             probe->waits})
      throw std::runtime_error(
          "Rejected batch upload recorded partial commands");
  };
  if (batch_uploads) {
    no_upload_commands([&] {
      batch->upload_image(sampled, std::as_bytes(std::span(texel)).first(3),
                          {&upload, 1});
    });
    no_upload_commands([&] { batch->upload_image(sampled, {}, {&upload, 1}); });
    no_upload_commands([&] {
      batch->upload_image(sampled, std::as_bytes(std::span(texel)), {});
    });
    no_upload_commands([&] {
      batch->upload_image(invalid_usage, std::as_bytes(std::span(texel)),
                          {&upload, 1});
    });
    no_upload_commands([&] {
      batch->upload_image(vertex, std::as_bytes(std::span(texel)),
                          {&upload, 1});
    });
    auto invalid_region = upload;
    invalid_region.imageExtent.width = 2;
    no_upload_commands([&] {
      batch->upload_image(sampled, std::as_bytes(std::span(texel)),
                          {&invalid_region, 1});
    });
    std::array<uint8_t, 4> source = texel;
    batch->upload_image(sampled, std::as_bytes(std::span(source)),
                        {&upload, 1});
    source = {255, 64, 255, 255};
    batch->upload_image(sampled_second, std::as_bytes(std::span(source)),
                        {&upload, 1});
    source.fill(0); // Both recorded uploads own their independent CPU snapshot.
    if (probe->copies != 2 || probe->barriers != 4 || probe->submits ||
        probe->waits)
      throw std::runtime_error(
          "Batch uploads must record two copies with no submission/wait");
  }
  VkClearValue clear{};
  batch->begin_pass(graph.groups[0], std::span(&output, 1),
                    std::span(&clear, 1));
  if (batch_uploads)
    no_upload_commands([&] {
      batch->upload_image(sampled, std::as_bytes(std::span(texel)),
                          {&upload, 1});
    });
  PipelineSpec pipeline;
  pipeline.render_pass = batch->render_pass();
  pipeline.vertex = vs;
  pipeline.fragment = ps;
  if (alpha_compare) {
    legacy::RenderState state;
    state.set(15, 1); // D3DRS_ALPHATESTENABLE
    state.set(25, alpha_compare);
    state.set(24, alpha_reference);
    auto resolved = state.resolve(1, false);
    if (!resolved.depth_behavior.fragment_discard)
      throw std::runtime_error("Alpha test must be an LRZ/discard obligation");
    pipeline.fragment_specialization =
        resolved.pipeline.fragment_specialization;
  }
  const std::array<legacy::VertexElement, 3> declaration = {
      {{0, 0, 3, 0, 0, 0}, {0, 16, 3, 0, 5, 0}, {0xff, 0, 17, 0, 0, 0}}};
  const std::array<legacy::ShaderInput, 2> shader_inputs = {
      {{0, 0, 0}, {5, 0, 1}}};
  const std::array<legacy::StreamLayout, 1> stream_layout = {
      {{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX}}};
  auto native_layout = legacy::vertex_layout(
      declaration, shader_inputs, stream_layout, [&](VkFormat format) {
        VkFormatProperties properties{};
        d.vk.GetPhysicalDeviceFormatProperties(d.physical, format, &properties);
        return bool(properties.bufferFeatures &
                    VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
      });
  pipeline.bindings = native_layout.bindings;
  pipeline.attributes = native_layout.attributes;
  auto primitive =
      legacy::primitive(4, 1); // D3DPT_TRIANGLELIST, one primitive.
  pipeline.topology = primitive.topology;
  VkPipelineColorBlendAttachmentState color{};
  color.colorWriteMask = 15;
  pipeline.blend = {color};
  rejects([&] {
    auto invalid = pipeline;
    invalid.fragment_specialization.push_back({9999, 1});
    renderer.create_pipeline(invalid);
  }); // Do not silently ignore an absent shader specialization.
  auto left = renderer.create_pipeline(pipeline);
  pipeline.subpass = 1;
  auto right = renderer.create_pipeline(pipeline);
  Draw draw;
  draw.pipeline = left;
  draw.count = primitive.element_count;
  draw.streams = {{vertex, 0, 0}};
  draw.viewport = {0, 0, float(width), float(height), 0, 1};
  draw.scissor = {{0, 0}, {width / 2, height}};
  draw.fragment_constants.c[0] = {1, 0, 0, alpha_compare ? left_alpha : 1.0f};
  rejects([&] {
    batch->draw(draw);
  }); // Shader-required texture must not fall back.
  draw.fragment_textures[0] = {sampled, sampler};
  batch->draw(draw);
  batch->next_subpass();
  draw.pipeline = right;
  draw.fragment_textures[0] = {sampled_second, sampler};
  draw.scissor.offset.x = width / 2;
  draw.fragment_constants.c[0] = {0, 1, 0, alpha_compare ? .75f : 1.0f};
  batch->draw(draw);
  batch->end_pass();
  batch->transition(output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = {width, height, 1};
  d.vk.CmdCopyImageToBuffer(batch->command(), renderer.image(output).handle,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            readback.handle, 1, &copy);
  d.buffer_barrier(batch->command(), readback.handle,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
  batch->submit();
  if (batch_uploads)
    no_upload_commands([&] {
      batch->upload_image(sampled, std::as_bytes(std::span(texel)),
                          {&upload, 1});
    });
  rejects([&] { renderer.destroy_buffer(vertex); });
  renderer.wait_all();
  if (batch_uploads && (probe->submits != 1 || probe->waits != 1))
    throw std::runtime_error(
        "Multiimage upload/draw must use only one batch submission/fence wait");
  std::vector<std::byte> pixels(width * height * 4);
  readback.read(0, pixels);
  for (uint32_t y = 0; y < height; ++y)
    for (uint32_t x = 0; x < width; ++x) {
      float alpha = alpha_compare ? (x < width / 2 ? left_alpha : .75f) : 1.0f;
      float reference = float(alpha_reference) / 255.0f;
      bool visible = true;
      switch (alpha_compare) {
      case 1:
        visible = false;
        break;
      case 2:
        visible = alpha < reference;
        break;
      case 3:
        visible = alpha == reference;
        break;
      case 4:
        visible = alpha <= reference;
        break;
      case 5:
        visible = alpha > reference;
        break;
      case 6:
        visible = alpha != reference;
        break;
      case 7:
        visible = alpha >= reference;
        break;
      default:
        break;
      }
      const std::array<int, 4> expected =
          !visible ? std::array<int, 4>{0, 0, 0, 0}
          : x < width / 2
              ? std::array<int, 4>{128, 0, 0, int(std::lround(alpha * 255))}
              : std::array<int, 4>{0, batch_uploads ? 64 : 255, 0,
                                   int(std::lround(alpha * 255))};
      for (uint32_t c = 0; c < 4; ++c)
        if (std::abs(
                int(std::to_integer<uint8_t>(pixels[(y * width + x) * 4 + c])) -
                expected[c]) > 1)
          throw std::runtime_error(
              "Frontend UBO/texture/subpass pixel mismatch at " +
              std::to_string(x) + "," + std::to_string(y));
    }
  renderer.destroy_buffer(vertex);
  rejects([&] { renderer.destroy_buffer(vertex); });
  std::cout << "frontend SM3->SPIR-V native descriptors, UBO snapshots, two "
               "subpasses, 512 pixels: PASS; alpha_compare="
            << alpha_compare << " reference=" << alpha_reference
            << " batch_uploads=" << batch_uploads << '\n';
  if (batch_uploads)
    std::cout << "Batch uploads: two immutable image/CPU snapshots, no "
                 "intermediate submit/wait, "
                 "one actual submit/fence, invalid requests recorded no "
                 "commands: PASS\n";
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc < 2)
      throw std::invalid_argument("Usage: mgr_vulkan_renderer_smoke "
                                  "synthetic-sm3-directory [device-name]");
    DeviceOptions options;
    bool alpha = false, uploads = false;
    for (int i = 2; i < argc; ++i) {
      if (std::string(argv[i]) == "--alpha")
        alpha = true;
      else if (std::string(argv[i]) == "--uploads")
        uploads = true;
      else
        options.device_name = argv[i];
    }
    Device device(options);
    const char *capture_path = std::getenv("MGR_SHADER_CAGE_CAPTURE");
    RenderDocCapture capture(device.instance, capture_path ? capture_path : "");
    if (capture_path && *capture_path && !capture.start(0))
      throw std::runtime_error("Explicit synthetic RenderDoc capture did not start");
    if (uploads) {
      if (alpha)
        throw std::invalid_argument(
            "Use separate --alpha and --uploads fixtures");
      run(device, argv[1], 0, 127, .25f, true);
    } else if (!alpha)
      run(device, argv[1]);
    else
      for (uint32_t compare = 1; compare <= 8; ++compare) {
        run(device, argv[1], compare, 127, .25f);
        run(device, argv[1], compare, 0, 0.0f);
        run(device, argv[1], compare, 255, 1.0f);
      }
    if (capture_path && *capture_path) {
      check(device.wait_idle(), "vkDeviceWaitIdle(synthetic capture)");
      if (!capture.finish(1))
        throw std::runtime_error("Explicit synthetic RenderDoc capture not saved");
    }
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
