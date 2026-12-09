#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

namespace mgr::vulkan {
void check(VkResult result, const char *operation);

// Native Linux Vulkan entrypoints only. No D3D/DXVK dependency.
#define MGR_VK_FUNCTIONS(X)                                                                            \
  X(DestroyInstance)                                                                                   \
  X(EnumeratePhysicalDevices)                                                                          \
  X(GetPhysicalDeviceProperties2)                                                                      \
  X(GetPhysicalDeviceFeatures2)                                                                        \
  X(GetPhysicalDeviceMemoryProperties)                                                                 \
  X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceFormatProperties) X(                    \
      GetPhysicalDeviceImageFormatProperties) X(EnumerateDeviceExtensionProperties)                    \
      X(CreateDevice) X(GetDeviceProcAddr) X(DestroyDevice) X(GetDeviceQueue) X(                       \
          DeviceWaitIdle) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements)              \
          X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(                          \
              UnmapMemory) X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges)                  \
              X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(                          \
                  BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateSampler)             \
                  X(DestroySampler) X(CreateCommandPool) X(DestroyCommandPool) X(                      \
                      AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer)              \
                      X(EndCommandBuffer) X(ResetCommandBuffer) X(ResetCommandPool) X(CmdPipelineBarrier2) X(                \
                          CmdCopyBuffer) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer)               \
                          X(CmdCopyImage) X(CreateFence) X(DestroyFence) X(                            \
                              WaitForFences) X(ResetFences) X(QueueSubmit2) X(CreateSemaphore)         \
                              X(DestroySemaphore) X(GetSemaphoreCounterValue) X(                       \
                                  WaitSemaphores) X(CreateRenderPass2) X(DestroyRenderPass)            \
                                  X(CreateFramebuffer) X(DestroyFramebuffer) X(                        \
                                      CmdBeginRenderPass2) X(CmdNextSubpass2) X(CmdEndRenderPass2)     \
                                      X(CreateShaderModule) X(DestroyShaderModule) X(                  \
                                          CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout)     \
                                          X(CreatePipelineLayout) X(DestroyPipelineLayout) X(          \
                                              CreateDescriptorPool) X(DestroyDescriptorPool)           \
                                              X(ResetDescriptorPool) X(AllocateDescriptorSets) X(      \
                                                  UpdateDescriptorSets) X(CreatePipelineCache)         \
                                                  X(DestroyPipelineCache) X(                           \
                                                      GetPipelineCacheData) X(CreateGraphicsPipelines) \
                                                      X(DestroyPipeline) X(                            \
                                                          CmdBindPipeline) X(CmdBindDescriptorSets)    \
                                                          X(CmdPushConstants) X(                       \
                                                              CmdSetViewport) X(CmdSetScissor)         \
                                                              X(CmdSetBlendConstants) X(               \
                                                                  CmdSetStencilReference)              \
                                                                  X(CmdBindVertexBuffers) X(           \
                                                                      CmdBindIndexBuffer)              \
                                                                      X(CmdDraw) X(                    \
                                                                          CmdDrawIndexed)              \
                                                                          X(CmdClearAttachments)       \
                                                                              X(CmdBlitImage) \
  X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) X(CmdBeginQuery) \
  X(CmdEndQuery) X(GetQueryPoolResults) X(CmdResolveImage) X(CmdWriteTimestamp2)
struct Dispatch {
#define MGR_DECLARE(name) PFN_vk##name name = nullptr;
  MGR_VK_FUNCTIONS(MGR_DECLARE)
#undef MGR_DECLARE
  PFN_vkGetPhysicalDeviceSurfaceSupportKHR GetPhysicalDeviceSurfaceSupportKHR =
      nullptr;
  PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR
      GetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
  PFN_vkGetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfaceFormatsKHR =
      nullptr;
  PFN_vkGetPhysicalDeviceSurfacePresentModesKHR
      GetPhysicalDeviceSurfacePresentModesKHR = nullptr;
  PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
  PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
  PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
  PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
  PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
  PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
};
struct DeviceOptions {
  std::string
      device_name; // Empty selects first graphics-capable physical device.
  bool validation = false;
  bool presentation = false;
  std::vector<const char *>
      instance_extensions; // WSI owner supplies platform extension.
};
struct Capabilities {
  VkPhysicalDeviceProperties properties{};
  VkPhysicalDeviceMemoryProperties memory{};
  bool float16 = false, timeline = false, anisotropy = false;
  bool depth_clamp = false, non_solid = false, independent_blend = false;
  bool bc = false, clip_distance = false, large_points = false;
  bool cube_array = false;
  bool astc_ldr = false, astc_hdr = false;
  bool sampler_mirror_clamp = false;
  bool occlusion_precise = false;
  bool format_a4r4g4b4 = false;
  bool multisampled_to_single = false;
  bool load_store_op_none = false;
  uint32_t timestamp_valid_bits = 0;
  std::vector<std::string> extensions;
  // Vulkan has no standard LRZ/GMEM-size query. Kernel snapshot is a separate
  // input.
};
class Device;
struct Buffer {
  Device *owner = nullptr;
  VkBuffer handle = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize size = 0, allocation_size = 0;
  VkMemoryPropertyFlags properties = 0;
  void *mapped = nullptr;
  Buffer() = default;
  ~Buffer();
  Buffer(const Buffer &) = delete;
  Buffer &operator=(const Buffer &) = delete;
  Buffer(Buffer &&) noexcept;
  Buffer &operator=(Buffer &&) noexcept;
  void reset() noexcept;
  void write(VkDeviceSize offset, std::span<const std::byte> data);
  void read(VkDeviceSize offset, std::span<std::byte> data);
};
struct ImageSpec {
  uint32_t width = 1, height = 1, mips = 1, layers = 1;
  VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
  bool transient = false, cube = false;
  bool multisampled_to_single = false;
  VkFormat srgb_format = VK_FORMAT_UNDEFINED;
  VkComponentMapping sampled_components{
      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
};
struct Image {
  Device *owner = nullptr;
  VkImage handle = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkImageView srgb_view = VK_NULL_HANDLE;
  VkImageView sampled_view = VK_NULL_HANDLE, srgb_sampled_view = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  ImageSpec spec;
  bool lazy = false;
  uint32_t memory_type_index = UINT32_MAX;
  VkMemoryPropertyFlags memory_properties = 0;
  Image() = default;
  ~Image();
  Image(const Image &) = delete;
  Image &operator=(const Image &) = delete;
  Image(Image &&) noexcept;
  Image &operator=(Image &&) noexcept;
  void reset() noexcept;
};
// Shader compiler's stable descriptor ABI; constants remain 32-bit even with
// FP16 ALU.
struct alignas(16) ShaderConstants {
  std::array<std::array<float, 4>, 256> c{};
  std::array<std::array<int32_t, 4>, 16> i{};
  std::array<std::array<uint32_t, 4>, 16> b{};
};
static_assert(sizeof(ShaderConstants) == 4608);
struct ShaderLayout {
  Device *owner = nullptr;
  std::array<VkDescriptorSetLayout, 4> sets{};
  VkPipelineLayout handle = VK_NULL_HANDLE;
  ShaderLayout() = default;
  ~ShaderLayout();
  ShaderLayout(const ShaderLayout &) = delete;
  ShaderLayout &operator=(const ShaderLayout &) = delete;
  ShaderLayout(ShaderLayout &&) noexcept;
  ShaderLayout &operator=(ShaderLayout &&) noexcept;
  void reset() noexcept;
};
struct PipelineSpec {
  struct Specialization {
    uint32_t id = 0;
    uint32_t value = 0; // uint/int/float bits, or VkBool32 for a bool constant.
  };
  VkRenderPass render_pass = VK_NULL_HANDLE;
  uint32_t subpass = 0;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  std::span<const uint32_t> vertex, fragment;
  std::vector<Specialization> fragment_specialization;
  std::vector<VkVertexInputBindingDescription> bindings;
  std::vector<VkVertexInputAttributeDescription> attributes;
  VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  bool primitive_restart = false;
  VkCullModeFlags cull = VK_CULL_MODE_NONE;
  VkFrontFace front_face = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  VkPolygonMode polygon_mode = VK_POLYGON_MODE_FILL;
  bool depth_test = false, depth_write = false, depth_clamp = false;
  VkCompareOp depth_compare = VK_COMPARE_OP_LESS_OR_EQUAL;
  bool stencil_test = false;
  VkStencilOpState stencil_front{}, stencil_back{};
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  bool alpha_to_coverage = false;
  std::vector<VkPipelineColorBlendAttachmentState> blend;
};
class Device {
  friend class Swapchain;
  void *library_ = nullptr;
  PFN_vkGetInstanceProcAddr get_instance_ = nullptr;
  bool presentation_ = false;
  std::mutex queue_mutex_;

public:
  Dispatch vk;
  Capabilities caps;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice handle = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queue_family = 0;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
  explicit Device(const DeviceOptions &options = {});
  ~Device();
  Device(const Device &) = delete;
  Device &operator=(const Device &) = delete;
  void shutdown() noexcept;
  PFN_vkVoidFunction instance_proc(const char *name) const;
  uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags required,
                       VkMemoryPropertyFlags preferred = 0) const;
  Buffer create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                       VkMemoryPropertyFlags required,
                       VkMemoryPropertyFlags preferred = 0);
  Image create_image(const ImageSpec &spec);
  VkSampler create_sampler(const VkSamplerCreateInfo &spec);
  ShaderLayout create_shader_layout();
  VkPipeline create_pipeline(const PipelineSpec &spec);
  VkCommandBuffer
  begin_commands(); // Command-pool access is render-thread owned.
  void submit_and_wait(VkCommandBuffer command);
  // Asynchronous caller owns fence/semaphore and resource retirement lifetimes.
  void submit(std::span<const VkSubmitInfo2> submissions, VkFence fence);
  VkResult
  wait_idle(); // Shares queue host synchronization with submit/present.
  void image_barrier(VkCommandBuffer command, VkImage image,
                     VkImageSubresourceRange range, VkImageLayout before,
                     VkImageLayout after, VkPipelineStageFlags2 src_stage,
                     VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                     VkAccessFlags2 dst_access) const;
  void buffer_barrier(VkCommandBuffer command, VkBuffer buffer,
                      VkPipelineStageFlags2 src_stage,
                      VkAccessFlags2 src_access,
                      VkPipelineStageFlags2 dst_stage,
                      VkAccessFlags2 dst_access) const;
  std::string describe_json() const;
};
// Select only advertised modes. Vulkan surfaces must support FIFO. A request
// without vsync must not miss IMMEDIATE when MAILBOX is unavailable.
inline VkPresentModeKHR select_present_mode(std::span<const VkPresentModeKHR> modes,
                                            bool vsync) {
  auto supported=[&](VkPresentModeKHR wanted) {
    for(auto mode:modes) if(mode==wanted) return true;
    return false;
  };
  if(!vsync) {
    if(supported(VK_PRESENT_MODE_MAILBOX_KHR)) return VK_PRESENT_MODE_MAILBOX_KHR;
    if(supported(VK_PRESENT_MODE_IMMEDIATE_KHR)) return VK_PRESENT_MODE_IMMEDIATE_KHR;
  }
  if(supported(VK_PRESENT_MODE_FIFO_KHR)) return VK_PRESENT_MODE_FIFO_KHR;
  throw std::invalid_argument("Surface does not advertise required FIFO present mode");
}
inline const char *present_mode_name(VkPresentModeKHR mode) {
  switch(mode) {
    case VK_PRESENT_MODE_MAILBOX_KHR:return "MAILBOX";
    case VK_PRESENT_MODE_IMMEDIATE_KHR:return "IMMEDIATE";
    case VK_PRESENT_MODE_FIFO_KHR:return "FIFO";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR:return "FIFO_RELAXED";
    default:return "OTHER";
  }
}
// WSI integration accepts a real native surface from the window owner. No
// window is created by the backend and no Wine/D3D rendering path is consulted.
class Swapchain {
  Device *owner_ = nullptr;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE; // Borrowed, must outlive this object.
public:
  VkSwapchainKHR handle = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{};
  bool transfer_destination = false;
  VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
  bool requested_vsync = true;
  uint32_t requested_image_count = 0;
  std::vector<VkImage> images;
  std::vector<VkImageView> views;
  Swapchain(Device &device, VkSurfaceKHR surface);
  ~Swapchain();
  Swapchain(const Swapchain &) = delete;
  Swapchain &operator=(const Swapchain &) = delete;
  void recreate(uint32_t width, uint32_t height, bool vsync = true);
  VkResult acquire(VkSemaphore available, uint32_t *index);
  VkResult present(uint32_t index, VkSemaphore complete);
  void reset() noexcept; // Caller must retire in-flight work before
                         // reset/destruction.
};
} // namespace mgr::vulkan
