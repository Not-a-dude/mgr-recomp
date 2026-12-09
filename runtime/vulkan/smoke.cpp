// Synthetic offscreen Vulkan verification. No game files, window or capture.
#include "backend.h"
#include "render_graph.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace mgr::vulkan;
namespace {
std::vector<uint32_t> read_spirv(const std::string &name) {
  std::ifstream file(name, std::ios::binary | std::ios::ate);
  auto size = file.tellg();
  if (size < 20 || static_cast<uint64_t>(size) % 4)
    throw std::runtime_error("Invalid SPIR-V file " + name);
  std::vector<uint32_t> code(static_cast<size_t>(size) / 4);
  file.seekg(0);
  file.read(reinterpret_cast<char *>(code.data()), size);
  if (!file)
    throw std::runtime_error("Truncated SPIR-V file " + name);
  return code;
}
struct Objects {
  Device &d;
  VkRenderPass renderpass = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  VkDescriptorSetLayout descriptor_layout = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  VkDescriptorPool descriptors = VK_NULL_HANDLE;
  std::vector<VkPipeline> pipelines;
  ~Objects() {
    d.wait_idle();
    for (auto p : pipelines)
      d.vk.DestroyPipeline(d.handle, p, nullptr);
    if (descriptors)
      d.vk.DestroyDescriptorPool(d.handle, descriptors, nullptr);
    if (pipeline_layout)
      d.vk.DestroyPipelineLayout(d.handle, pipeline_layout, nullptr);
    if (descriptor_layout)
      d.vk.DestroyDescriptorSetLayout(d.handle, descriptor_layout, nullptr);
    if (framebuffer)
      d.vk.DestroyFramebuffer(d.handle, framebuffer, nullptr);
    if (renderpass)
      d.vk.DestroyRenderPass(d.handle, renderpass, nullptr);
  }
};
void run(Device &d, const std::string &directory, bool fp16) {
  constexpr uint32_t width = 64, height = 64;
  if (fp16 && !d.caps.float16)
    throw std::runtime_error("Requested FP16 smoke unsupported");
  // Three logical attachments: tile-local color, stored output, tile-local
  // depth.
  Attachment local;
  local.name = "tile-local-color";
  local.format = VK_FORMAT_R8G8B8A8_UNORM;
  local.width = width;
  local.height = height;
  local.load = VK_ATTACHMENT_LOAD_OP_CLEAR;
  Attachment output = local;
  output.name = "readback-output";
  output.external_output = true;
  output.store = VK_ATTACHMENT_STORE_OP_STORE;
  output.final_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  Attachment depth = local;
  depth.name = "depth";
  depth.format = VK_FORMAT_D32_SFLOAT;
  depth.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
  Pass first;
  first.name = "synthetic-opaque";
  first.colors = {0};
  first.depth = 2;
  Pass second;
  second.name = "synthetic-tile-input";
  second.colors = {1};
  second.reads = {{0, ReadKind::InputAttachment}};
  PlannerOptions options;
  options.gmem_budget_hint_bytes = 524288;
  auto graph =
      compile_render_graph({local, output, depth}, {first, second}, options);
  if (graph.groups.size() != 1 || graph.groups[0].subpasses.size() != 2)
    throw std::runtime_error("Subpass fusion failed");
  auto &plan = graph.groups[0];
  if (!plan.subpasses[0].lrz.candidate)
    throw std::runtime_error("Opaque depth pass lost LRZ eligibility");
  auto transient = [&](AttachmentId id) {
    return std::find(plan.transient_attachments.begin(),
                     plan.transient_attachments.end(),
                     id) != plan.transient_attachments.end();
  };
  ImageSpec color_spec;
  color_spec.width = width;
  color_spec.height = height;
  color_spec.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
  color_spec.transient = transient(0);
  auto color = d.create_image(color_spec);
  ImageSpec output_spec = color_spec;
  output_spec.transient = false;
  output_spec.usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  auto target = d.create_image(output_spec);
  ImageSpec depth_spec = color_spec;
  depth_spec.format = VK_FORMAT_D32_SFLOAT;
  depth_spec.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
  depth_spec.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
  depth_spec.transient = transient(2);
  auto zbuffer = d.create_image(depth_spec);
  auto readback =
      d.create_buffer(width * height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  // Misusing transient for sampled textures must fail before Vulkan allocation.
  bool rejected = false;
  try {
    ImageSpec bad = color_spec;
    bad.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    auto invalid = d.create_image(bad);
    (void)invalid;
  } catch (const std::invalid_argument &) {
    rejected = true;
  }
  if (!rejected)
    throw std::runtime_error("Unsafe transient texture was accepted");
  Objects owned{d};
  check(create_render_pass(d.handle, d.vk.CreateRenderPass2, plan,
                           &owned.renderpass),
        "create_render_pass");
  std::vector<VkImageView> views;
  std::vector<VkClearValue> clears;
  for (auto id : plan.attachment_ids) {
    views.push_back(id == 0   ? color.view
                    : id == 1 ? target.view
                              : zbuffer.view);
    VkClearValue clear{};
    if (id == 2)
      clear.depthStencil = {1, 0};
    else
      clear.color = {{0, 0, 0, 0}};
    clears.push_back(clear);
  }
  VkFramebufferCreateInfo framebuffer{
      VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  framebuffer.renderPass = owned.renderpass;
  framebuffer.attachmentCount = views.size();
  framebuffer.pAttachments = views.data();
  framebuffer.width = width;
  framebuffer.height = height;
  framebuffer.layers = 1;
  check(d.vk.CreateFramebuffer(d.handle, &framebuffer, nullptr,
                               &owned.framebuffer),
        "vkCreateFramebuffer");
  VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                                       1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                       nullptr};
  VkDescriptorSetLayoutCreateInfo set_info{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = 1;
  set_info.pBindings = &binding;
  check(d.vk.CreateDescriptorSetLayout(d.handle, &set_info, nullptr,
                                       &owned.descriptor_layout),
        "vkCreateDescriptorSetLayout");
  VkPipelineLayoutCreateInfo layout{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout.setLayoutCount = 1;
  layout.pSetLayouts = &owned.descriptor_layout;
  check(d.vk.CreatePipelineLayout(d.handle, &layout, nullptr,
                                  &owned.pipeline_layout),
        "vkCreatePipelineLayout");
  VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1};
  VkDescriptorPoolCreateInfo pool{
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool.maxSets = 1;
  pool.poolSizeCount = 1;
  pool.pPoolSizes = &pool_size;
  check(d.vk.CreateDescriptorPool(d.handle, &pool, nullptr, &owned.descriptors),
        "vkCreateDescriptorPool");
  VkDescriptorSetAllocateInfo alloc{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  alloc.descriptorPool = owned.descriptors;
  alloc.descriptorSetCount = 1;
  alloc.pSetLayouts = &owned.descriptor_layout;
  VkDescriptorSet input;
  check(d.vk.AllocateDescriptorSets(d.handle, &alloc, &input),
        "vkAllocateDescriptorSets");
  VkDescriptorImageInfo image{};
  image.imageView = color.view;
  image.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = input;
  write.dstBinding = 0;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
  write.pImageInfo = &image;
  d.vk.UpdateDescriptorSets(d.handle, 1, &write, 0, nullptr);
  auto vertex = read_spirv(directory + "/fullscreen.vert.spv"),
       fragment = read_spirv(directory + "/fill.frag.spv"),
       consume = read_spirv(directory +
                            (fp16 ? "/input16.frag.spv" : "/input.frag.spv"));
  PipelineSpec pipeline;
  pipeline.render_pass = owned.renderpass;
  pipeline.layout = owned.pipeline_layout;
  pipeline.vertex = vertex;
  pipeline.fragment = fragment;
  pipeline.depth_test = true;
  pipeline.depth_write = true;
  VkPipelineColorBlendAttachmentState blend{};
  blend.colorWriteMask = 15;
  pipeline.blend = {blend};
  owned.pipelines.push_back(d.create_pipeline(pipeline));
  pipeline.subpass = 1;
  pipeline.fragment = consume;
  pipeline.depth_test = false;
  pipeline.depth_write = false;
  owned.pipelines.push_back(d.create_pipeline(pipeline));
  auto command = d.begin_commands();
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = owned.renderpass;
  begin.framebuffer = owned.framebuffer;
  begin.renderArea = {{0, 0}, {width, height}};
  begin.clearValueCount = clears.size();
  begin.pClearValues = clears.data();
  VkSubpassBeginInfo sub_begin{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
  sub_begin.contents = VK_SUBPASS_CONTENTS_INLINE;
  VkSubpassEndInfo sub_end{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
  d.vk.CmdBeginRenderPass2(command, &begin, &sub_begin);
  VkViewport viewport{0, 0, float(width), float(height), 0, 1};
  VkRect2D scissor{{0, 0}, {width, height}};
  d.vk.CmdSetViewport(command, 0, 1, &viewport);
  d.vk.CmdSetScissor(command, 0, 1, &scissor);
  float constants[4] = {};
  d.vk.CmdSetBlendConstants(command, constants);
  d.vk.CmdSetStencilReference(command, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
  d.vk.CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                       owned.pipelines[0]);
  d.vk.CmdDraw(command, 3, 1, 0, 0);
  d.vk.CmdNextSubpass2(command, &sub_begin, &sub_end);
  d.vk.CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                       owned.pipelines[1]);
  d.vk.CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             owned.pipeline_layout, 0, 1, &input, 0, nullptr);
  d.vk.CmdDraw(command, 3, 1, 0, 0);
  d.vk.CmdEndRenderPass2(command, &sub_end);
  d.image_barrier(
      command, target.handle, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
      VK_ACCESS_2_TRANSFER_READ_BIT);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = {width, height, 1};
  d.vk.CmdCopyImageToBuffer(command, target.handle,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            readback.handle, 1, &copy);
  d.buffer_barrier(command, readback.handle, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                   VK_ACCESS_2_HOST_READ_BIT);
  d.submit_and_wait(command);
  std::vector<std::byte> pixels(width * height * 4);
  readback.read(0, pixels);
  const std::array<int, 4> expected = {64, 128, 191, 255};
  for (uint32_t i = 0; i < width * height; ++i)
    for (uint32_t channel = 0; channel < 4; ++channel)
      if (std::abs(int(std::to_integer<uint8_t>(pixels[i * 4 + channel])) -
                   expected[channel]) > 1)
        throw std::runtime_error("Pixel mismatch at " + std::to_string(i) +
                                 " channel " + std::to_string(channel));
  // Exercise memory transfer paths, offsets/bounds and persistently mapped
  // uploads.
  auto upload = d.create_buffer(128, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  auto download = d.create_buffer(128, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  std::array<std::byte, 73> pattern{};
  for (size_t i = 0; i < pattern.size(); ++i)
    pattern[i] = std::byte(i ^ 0x5a);
  upload.write(7, pattern);
  auto copy_cmd = d.begin_commands();
  // Exercise exact unaligned host slices and byte-granular buffer-copy ranges.
  VkBufferCopy region{7, 11, pattern.size()};
  d.vk.CmdCopyBuffer(copy_cmd, upload.handle, download.handle, 1, &region);
  d.buffer_barrier(copy_cmd, download.handle, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                   VK_ACCESS_2_HOST_READ_BIT);
  d.submit_and_wait(copy_cmd);
  std::array<std::byte, 73> result{};
  download.read(11, result);
  if (result != pattern)
    throw std::runtime_error("Upload/copy/readback mismatch");
  auto shader_layout =
      d.create_shader_layout(); // Check actual shared shader ABI creation.
  std::cout << "{\"status\":\"passed\",\"subpasses\":2,\"pixels_checked\":"
            << width * height
            << ",\"float16_alu\":" << (fp16 ? "true" : "false")
            << ",\"transient_color_lazy\":" << (color.lazy ? "true" : "false")
            << ",\"transient_depth_lazy\":" << (zbuffer.lazy ? "true" : "false")
            << ",\"lrz_candidate\":true,\"gmem_tile_estimate\":"
            << plan.estimated_tile_bytes << "}\n";
}
} // namespace
int main(int argc, char **argv) {
  try {
    DeviceOptions options;
    std::string directory;
    bool fp16 = false, probe = false, all = false;
    for (int i = 1; i < argc; ++i) {
      std::string arg = argv[i];
      if (arg == "--probe")
        probe = true;
      else if (arg == "--fp16")
        fp16 = true;
      else if (arg == "--all")
        all = true;
      else if (arg == "--validation")
        options.validation = true;
      else if (arg == "--device" && i + 1 < argc)
        options.device_name = argv[++i];
      else
        directory = arg;
    }
    Device device(options);
    if (probe) {
      std::cout << device.describe_json();
      return 0;
    }
    if (directory.empty())
      throw std::invalid_argument("Usage: mgr_vulkan_smoke [--probe|--fp16] "
                                  "[--device name] shader-directory");
    run(device, directory, fp16);
    if (all && !fp16 && device.caps.float16)
      run(device, directory, true);
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
