#include "backend.h"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace mgr::vulkan {
void check(VkResult result, const char *operation) {
  if (result != VK_SUCCESS)
    throw std::runtime_error(std::string(operation) +
                             ": VkResult=" + std::to_string(result));
}
namespace {
template <class T> T required(PFN_vkVoidFunction ptr, const char *name) {
  if (!ptr)
    throw std::runtime_error(std::string("Missing Vulkan entrypoint ") + name);
  return reinterpret_cast<T>(ptr);
}
std::string quoted(const char *text) {
  std::string result = "\"";
  for (; *text; ++text) {
    if (*text == '"' || *text == '\\')
      result += '\\';
    if (static_cast<unsigned char>(*text) < 32)
      result += ' ';
    else
      result += *text;
  }
  return result + '"';
}
} // namespace
Device::Device(const DeviceOptions &options) {
  try {
    library_ = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library_)
      throw std::runtime_error("Cannot load native libvulkan.so.1");
    get_instance_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(library_, "vkGetInstanceProcAddr"));
    if (!get_instance_)
      throw std::runtime_error("Missing vkGetInstanceProcAddr");
    auto create_instance = required<PFN_vkCreateInstance>(
        get_instance_(VK_NULL_HANDLE, "vkCreateInstance"), "vkCreateInstance");
    auto enumerate_layers = required<PFN_vkEnumerateInstanceLayerProperties>(
        get_instance_(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"),
        "vkEnumerateInstanceLayerProperties");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "MGR native Vulkan";
    app.applicationVersion = 1;
    app.pEngineName = "mgr-recomp";
    app.engineVersion = 1;
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<const char *> extensions = options.instance_extensions;
    if (options.presentation &&
        std::find_if(extensions.begin(), extensions.end(), [](const char *e) {
          return std::strcmp(e, VK_KHR_SURFACE_EXTENSION_NAME) == 0;
        }) == extensions.end())
      extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    const char *layer = "VK_LAYER_KHRONOS_validation";
    if (options.validation) {
      uint32_t n = 0;
      check(enumerate_layers(&n, nullptr),
            "vkEnumerateInstanceLayerProperties");
      std::vector<VkLayerProperties> available(n);
      check(enumerate_layers(&n, available.data()),
            "vkEnumerateInstanceLayerProperties");
      if (std::none_of(available.begin(), available.end(), [&](const auto &p) {
            return std::strcmp(p.layerName, layer) == 0;
          }))
        throw std::runtime_error(
            "Requested Vulkan validation layer unavailable");
    }
    VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance_info.pApplicationInfo = &app;
    instance_info.enabledExtensionCount = extensions.size();
    instance_info.ppEnabledExtensionNames = extensions.data();
    instance_info.enabledLayerCount = options.validation ? 1 : 0;
    instance_info.ppEnabledLayerNames = options.validation ? &layer : nullptr;
    check(create_instance(&instance_info, nullptr, &instance),
          "vkCreateInstance");
    // Load instance-level functions before physical-device discovery.
#define MGR_INSTANCE(name)                                                     \
  vk.name =                                                                    \
      required<PFN_vk##name>(get_instance_(instance, "vk" #name), "vk" #name)
    MGR_INSTANCE(DestroyInstance);
    MGR_INSTANCE(EnumeratePhysicalDevices);
    MGR_INSTANCE(GetPhysicalDeviceProperties2);
    MGR_INSTANCE(GetPhysicalDeviceFeatures2);
    MGR_INSTANCE(GetPhysicalDeviceMemoryProperties);
    MGR_INSTANCE(GetPhysicalDeviceQueueFamilyProperties);
    MGR_INSTANCE(GetPhysicalDeviceFormatProperties);
    MGR_INSTANCE(GetPhysicalDeviceImageFormatProperties);
    MGR_INSTANCE(EnumerateDeviceExtensionProperties);
    MGR_INSTANCE(CreateDevice);
    MGR_INSTANCE(GetDeviceProcAddr);
#undef MGR_INSTANCE
    uint32_t count = 0;
    check(vk.EnumeratePhysicalDevices(instance, &count, nullptr),
          "vkEnumeratePhysicalDevices");
    std::vector<VkPhysicalDevice> devices(count);
    check(vk.EnumeratePhysicalDevices(instance, &count, devices.data()),
          "vkEnumeratePhysicalDevices");
    for (auto candidate : devices) {
      VkPhysicalDeviceProperties2 properties{
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      vk.GetPhysicalDeviceProperties2(candidate, &properties);
      if (!options.device_name.empty() &&
          std::string(properties.properties.deviceName)
                  .find(options.device_name) == std::string::npos)
        continue;
      if (properties.properties.apiVersion < VK_API_VERSION_1_3)
        continue;
      uint32_t n = 0;
      vk.GetPhysicalDeviceQueueFamilyProperties(candidate, &n, nullptr);
      std::vector<VkQueueFamilyProperties> families(n);
      vk.GetPhysicalDeviceQueueFamilyProperties(candidate, &n, families.data());
      for (uint32_t i = 0; i < n; ++i)
        if (families[i].queueCount &&
            (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
          physical = candidate;
          queue_family = i;
          caps.timestamp_valid_bits = families[i].timestampValidBits;
          caps.properties = properties.properties;
          break;
        }
      if (physical)
        break;
    }
    if (!physical)
      throw std::runtime_error("No matching Vulkan 1.3 graphics device");
    VkPhysicalDeviceVulkan13Features f13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDevice4444FormatsFeaturesEXT f4444{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
    VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT f_msrtss{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT};
    f4444.pNext=&f_msrtss;
    f13.pNext = &f4444;
    VkPhysicalDeviceVulkan12Features f12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.pNext = &f13;
    VkPhysicalDeviceFeatures2 features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = &f12;
    vk.GetPhysicalDeviceFeatures2(physical, &features);
    if (!f13.synchronization2)
      throw std::runtime_error("synchronization2 required");
    caps.float16 = f12.shaderFloat16;
    caps.sampler_mirror_clamp = f12.samplerMirrorClampToEdge;
    caps.occlusion_precise = features.features.occlusionQueryPrecise;
    caps.timeline = f12.timelineSemaphore;
    caps.anisotropy = features.features.samplerAnisotropy;
    caps.depth_clamp = features.features.depthClamp;
    caps.non_solid = features.features.fillModeNonSolid;
    caps.independent_blend = features.features.independentBlend;
    caps.bc = features.features.textureCompressionBC;
    caps.astc_ldr = features.features.textureCompressionASTC_LDR;
    caps.astc_hdr = f13.textureCompressionASTC_HDR;
    caps.clip_distance = features.features.shaderClipDistance;
    caps.large_points = features.features.largePoints;
    caps.cube_array = features.features.imageCubeArray;
    vk.GetPhysicalDeviceMemoryProperties(physical, &caps.memory);
    uint32_t n = 0;
    check(vk.EnumerateDeviceExtensionProperties(physical, nullptr, &n, nullptr),
          "vkEnumerateDeviceExtensionProperties");
    std::vector<VkExtensionProperties> available(n);
    check(vk.EnumerateDeviceExtensionProperties(physical, nullptr, &n,
                                                available.data()),
          "vkEnumerateDeviceExtensionProperties");
    for (const auto &p : available)
      caps.extensions.emplace_back(p.extensionName);
    caps.format_a4r4g4b4 = f4444.formatA4R4G4B4 &&
        std::find(caps.extensions.begin(),caps.extensions.end(),VK_EXT_4444_FORMATS_EXTENSION_NAME)!=caps.extensions.end();
    std::vector<const char *> device_extensions;
    // No feature structure: this extension's final-subpass flag lets Turnip
    // keep input attachments in GMEM and write the shader resolve to sysmem.
    if (std::find(caps.extensions.begin(), caps.extensions.end(),
                  VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME) !=
        caps.extensions.end())
      device_extensions.push_back(VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME);
    bool has_fdm = std::find(caps.extensions.begin(), caps.extensions.end(),
                             VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME) !=
                   caps.extensions.end();
    if (has_fdm)
      device_extensions.push_back(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
    // STORE_OP_NONE is core in 1.3. LOAD_OP_NONE still needs this extension;
    // it is used only for depth/stencil aspects untouched by the entire pass.
    for (const char *name : {VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME,
                             VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME})
      if (std::find(caps.extensions.begin(), caps.extensions.end(), name) !=
          caps.extensions.end()) {
        caps.load_store_op_none = true;
        device_extensions.push_back(name);
        break;
      }
    caps.multisampled_to_single=f_msrtss.multisampledRenderToSingleSampled &&
        std::find(caps.extensions.begin(),caps.extensions.end(),VK_EXT_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_EXTENSION_NAME)!=caps.extensions.end();
    if(caps.multisampled_to_single)
      device_extensions.push_back(VK_EXT_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_EXTENSION_NAME);
    if(caps.format_a4r4g4b4)
      device_extensions.push_back(VK_EXT_4444_FORMATS_EXTENSION_NAME);
    if (options.presentation) {
      if (std::find(caps.extensions.begin(), caps.extensions.end(),
                    VK_KHR_SWAPCHAIN_EXTENSION_NAME) == caps.extensions.end())
        throw std::runtime_error("VK_KHR_swapchain unavailable");
      device_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    // Enable only used features. FP16 ALU never implies 16-bit UBO/storage
    // support.
    VkPhysicalDeviceVulkan13Features enabled13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDevice4444FormatsFeaturesEXT enabled4444{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
    VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT enabled_msrtss{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT};
    if(caps.multisampled_to_single) {
      enabled_msrtss.multisampledRenderToSingleSampled=VK_TRUE;
      enabled13.pNext=&enabled_msrtss;
    }
    if(caps.format_a4r4g4b4) {
      enabled4444.formatA4R4G4B4=VK_TRUE;
      enabled4444.pNext=enabled13.pNext;
      enabled13.pNext=&enabled4444;
    }
    VkPhysicalDeviceFragmentDensityMapFeaturesEXT enabled_fdm{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
    if (has_fdm) {
      enabled_fdm.fragmentDensityMap = VK_TRUE;
      enabled_fdm.pNext = enabled13.pNext;
      enabled13.pNext = &enabled_fdm;
    }
    enabled13.synchronization2 = VK_TRUE;
    enabled13.textureCompressionASTC_HDR = caps.astc_hdr;
    VkPhysicalDeviceVulkan12Features enabled12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    enabled12.pNext = &enabled13;
    enabled12.shaderFloat16 = caps.float16;
    enabled12.samplerMirrorClampToEdge = caps.sampler_mirror_clamp;
    enabled12.timelineSemaphore = caps.timeline;
    VkPhysicalDeviceFeatures enabled{};
    enabled.occlusionQueryPrecise = caps.occlusion_precise;
    enabled.fragmentStoresAndAtomics = features.features.fragmentStoresAndAtomics;
    enabled.samplerAnisotropy = caps.anisotropy;
    enabled.depthClamp = caps.depth_clamp;
    enabled.fillModeNonSolid = caps.non_solid;
    enabled.independentBlend = caps.independent_blend;
    enabled.textureCompressionBC = caps.bc;
    enabled.textureCompressionASTC_LDR = caps.astc_ldr;
    enabled.shaderClipDistance = caps.clip_distance;
    enabled.largePoints = caps.large_points;
    enabled.imageCubeArray = caps.cube_array;
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info{
        VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue_info.queueFamilyIndex = queue_family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.pNext = &enabled12;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue_info;
    info.pEnabledFeatures = &enabled;
    info.enabledExtensionCount = device_extensions.size();
    info.ppEnabledExtensionNames = device_extensions.data();
    check(vk.CreateDevice(physical, &info, nullptr, &handle), "vkCreateDevice");
    // vkGetInstanceProcAddr also returns device entrypoints. Resolve every core
    // symbol through vkGetDeviceProcAddr where available, retaining instance
    // ones.
#define MGR_LOAD(name)                                                         \
  if (!vk.name)                                                                \
    vk.name = required<PFN_vk##name>(vk.GetDeviceProcAddr(handle, "vk" #name), \
                                     "vk" #name);
    MGR_VK_FUNCTIONS(MGR_LOAD)
#undef MGR_LOAD
    vk.GetDeviceQueue(handle, queue_family, 0, &queue);
    presentation_ = options.presentation;
    if (presentation_) {
#define MGR_WSI_INSTANCE(name)                                                 \
  vk.name =                                                                    \
      required<PFN_vk##name>(get_instance_(instance, "vk" #name), "vk" #name)
      MGR_WSI_INSTANCE(GetPhysicalDeviceSurfaceSupportKHR);
      MGR_WSI_INSTANCE(GetPhysicalDeviceSurfaceCapabilitiesKHR);
      MGR_WSI_INSTANCE(GetPhysicalDeviceSurfaceFormatsKHR);
      MGR_WSI_INSTANCE(GetPhysicalDeviceSurfacePresentModesKHR);
      MGR_WSI_INSTANCE(DestroySurfaceKHR);
#undef MGR_WSI_INSTANCE
#define MGR_WSI_DEVICE(name)                                                   \
  vk.name = required<PFN_vk##name>(vk.GetDeviceProcAddr(handle, "vk" #name),   \
                                   "vk" #name)
      MGR_WSI_DEVICE(CreateSwapchainKHR);
      MGR_WSI_DEVICE(DestroySwapchainKHR);
      MGR_WSI_DEVICE(GetSwapchainImagesKHR);
      MGR_WSI_DEVICE(AcquireNextImageKHR);
      MGR_WSI_DEVICE(QueuePresentKHR);
#undef MGR_WSI_DEVICE
    }
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = queue_family;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    check(vk.CreateCommandPool(handle, &pool, nullptr, &command_pool),
          "vkCreateCommandPool");
    VkPipelineCacheCreateInfo cache{
        VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    check(vk.CreatePipelineCache(handle, &cache, nullptr, &pipeline_cache),
          "vkCreatePipelineCache");
  } catch (...) {
    shutdown();
    throw;
  }
}
Device::~Device() { shutdown(); }
void Device::shutdown() noexcept {
  if (handle) {
    if (vk.DeviceWaitIdle) {
      std::lock_guard lock(queue_mutex_);
      vk.DeviceWaitIdle(handle);
    }
    if (pipeline_cache && vk.DestroyPipelineCache)
      vk.DestroyPipelineCache(handle, pipeline_cache, nullptr);
    if (command_pool && vk.DestroyCommandPool)
      vk.DestroyCommandPool(handle, command_pool, nullptr);
    if (vk.DestroyDevice)
      vk.DestroyDevice(handle, nullptr);
  }
  handle = VK_NULL_HANDLE;
  pipeline_cache = VK_NULL_HANDLE;
  command_pool = VK_NULL_HANDLE;
  if (instance && vk.DestroyInstance)
    vk.DestroyInstance(instance, nullptr);
  instance = VK_NULL_HANDLE;
  if (library_)
    dlclose(library_);
  library_ = nullptr;
}
PFN_vkVoidFunction Device::instance_proc(const char *name) const {
  return get_instance_(instance, name);
}
uint32_t Device::memory_type(uint32_t bits,
                             VkMemoryPropertyFlags required_flags,
                             VkMemoryPropertyFlags preferred) const {
  uint32_t best = UINT32_MAX;
  int score = -1;
  for (uint32_t i = 0; i < caps.memory.memoryTypeCount; ++i) {
    auto flags = caps.memory.memoryTypes[i].propertyFlags;
    if ((flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) &&
        !((required_flags | preferred) &
          VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))
      continue;
    if (!(bits & (1u << i)) || (flags & required_flags) != required_flags)
      continue;
    int candidate = std::popcount(flags & preferred);
    if (candidate > score) {
      best = i;
      score = candidate;
    }
  }
  if (best == UINT32_MAX)
    throw std::runtime_error("No suitable Vulkan memory type");
  return best;
}
Buffer Device::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                             VkMemoryPropertyFlags required_flags,
                             VkMemoryPropertyFlags preferred) {
  if (!size)
    throw std::invalid_argument("Zero-sized buffer");
  Buffer b;
  b.owner = this;
  b.size = size;
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = size;
  info.usage = usage;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vk.CreateBuffer(handle, &info, nullptr, &b.handle), "vkCreateBuffer");
  VkMemoryRequirements req;
  vk.GetBufferMemoryRequirements(handle, b.handle, &req);
  VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex =
      memory_type(req.memoryTypeBits, required_flags, preferred);
  b.allocation_size = req.size;
  b.properties = caps.memory.memoryTypes[alloc.memoryTypeIndex].propertyFlags;
  check(vk.AllocateMemory(handle, &alloc, nullptr, &b.memory),
        "vkAllocateMemory(buffer)");
  check(vk.BindBufferMemory(handle, b.handle, b.memory, 0),
        "vkBindBufferMemory");
  if (b.properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
    check(vk.MapMemory(handle, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped),
          "vkMapMemory");
  return b;
}
Buffer::~Buffer() { reset(); }
Buffer::Buffer(Buffer &&b) noexcept { *this = std::move(b); }
Buffer &Buffer::operator=(Buffer &&b) noexcept {
  if (this != &b) {
    reset();
    owner = std::exchange(b.owner, nullptr);
    handle = std::exchange(b.handle, VK_NULL_HANDLE);
    memory = std::exchange(b.memory, VK_NULL_HANDLE);
    mapped = std::exchange(b.mapped, nullptr);
    size = b.size;
    allocation_size = b.allocation_size;
    properties = b.properties;
  }
  return *this;
}
void Buffer::reset() noexcept {
  if (owner) {
    if (mapped)
      owner->vk.UnmapMemory(owner->handle, memory);
    if (handle)
      owner->vk.DestroyBuffer(owner->handle, handle, nullptr);
    if (memory)
      owner->vk.FreeMemory(owner->handle, memory, nullptr);
  }
  owner = nullptr;
  handle = VK_NULL_HANDLE;
  memory = VK_NULL_HANDLE;
  mapped = nullptr;
}
namespace {
void mapped_range(Buffer &b, VkDeviceSize offset, size_t bytes,
                  bool invalidate) {
  if (!b.mapped || offset > b.size || bytes > b.size - offset)
    throw std::out_of_range("Mapped buffer range");
  if (!bytes || (b.properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
    return;
  VkDeviceSize atom = b.owner->caps.properties.limits.nonCoherentAtomSize;
  VkDeviceSize first = offset / atom * atom;
  VkDeviceSize end =
      std::min(b.allocation_size, ((offset + bytes + atom - 1) / atom) * atom);
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = b.memory;
  range.offset = first;
  range.size = end - first;
  if (invalidate)
    check(b.owner->vk.InvalidateMappedMemoryRanges(b.owner->handle, 1, &range),
          "vkInvalidateMappedMemoryRanges");
  else
    check(b.owner->vk.FlushMappedMemoryRanges(b.owner->handle, 1, &range),
          "vkFlushMappedMemoryRanges");
}
} // namespace
void Buffer::write(VkDeviceSize offset, std::span<const std::byte> data) {
  if (!mapped || offset > size || data.size() > size - offset)
    throw std::out_of_range("Buffer write");
  if (data.empty())
    return;
  std::memcpy(static_cast<std::byte *>(mapped) + offset, data.data(),
              data.size());
  mapped_range(*this, offset, data.size(), false);
}
void Buffer::read(VkDeviceSize offset, std::span<std::byte> data) {
  mapped_range(*this, offset, data.size(), true);
  if (!data.empty())
    std::memcpy(data.data(), static_cast<std::byte *>(mapped) + offset,
                data.size());
}
Image Device::create_image(const ImageSpec &spec) {
  if(spec.format==VK_FORMAT_A4R4G4B4_UNORM_PACK16 && !caps.format_a4r4g4b4)
    throw std::invalid_argument("formatA4R4G4B4 unavailable");
  if (spec.cube && spec.layers > 6 && !caps.cube_array)
    throw std::invalid_argument("imageCubeArray unavailable");
  if (!spec.width || !spec.height || !spec.mips || !spec.layers)
    throw std::invalid_argument("Empty image extent");
  constexpr VkImageUsageFlags attachment_usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
  if (spec.transient &&
      ((spec.usage & ~attachment_usage) ||
       !(spec.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))))
    throw std::invalid_argument("Transient image cannot be sampled, stored or "
                                "copied outside attachment use");
  if (spec.cube && (spec.width != spec.height || spec.layers % 6 ||
                    spec.samples != VK_SAMPLE_COUNT_1_BIT))
    throw std::invalid_argument("Invalid cube image");
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.extent = {spec.width, spec.height, 1};
  info.format = spec.format;
  info.mipLevels = spec.mips;
  info.arrayLayers = spec.layers;
  info.samples = spec.samples;
  if(spec.multisampled_to_single) {
    if(!caps.multisampled_to_single || spec.samples!=VK_SAMPLE_COUNT_1_BIT)
      throw std::invalid_argument("Invalid multisampled-render-to-single image");
    info.flags|=VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;
  }
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = spec.usage |
               (spec.transient ? VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT : 0);
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (spec.cube)
    info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
  std::array<VkFormat, 2> view_formats{spec.format, spec.srgb_format};
  VkImageFormatListCreateInfo format_list{
      VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
  bool mutable_srgb = spec.srgb_format != VK_FORMAT_UNDEFINED &&
                      spec.srgb_format != spec.format;
  if (mutable_srgb) {
    info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    format_list.viewFormatCount = 2;
    format_list.pViewFormats = view_formats.data();
    info.pNext = &format_list;
  }
  VkImageFormatProperties supported{};
  check(vk.GetPhysicalDeviceImageFormatProperties(
            physical, info.format, info.imageType, info.tiling, info.usage,
            info.flags, &supported),
        "vkGetPhysicalDeviceImageFormatProperties");
  if (spec.width > supported.maxExtent.width ||
      spec.height > supported.maxExtent.height ||
      spec.mips > supported.maxMipLevels ||
      spec.layers > supported.maxArrayLayers ||
      !(supported.sampleCounts & spec.samples))
    throw std::invalid_argument("Unsupported image dimensions/samples");
  Image image;
  image.owner = this;
  image.spec = spec;
  check(vk.CreateImage(handle, &info, nullptr, &image.handle), "vkCreateImage");
  VkMemoryRequirements req;
  vk.GetImageMemoryRequirements(handle, image.handle, &req);
  VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex =
      memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                  spec.transient ? VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT : 0);
  image.lazy = caps.memory.memoryTypes[alloc.memoryTypeIndex].propertyFlags &
               VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
  image.memory_type_index=alloc.memoryTypeIndex;
  image.memory_properties=caps.memory.memoryTypes[alloc.memoryTypeIndex].propertyFlags;
  if(const char *profile=std::getenv("MGR_NATIVE_PROFILE"); profile && *profile && std::strcmp(profile,"0"))
    std::fprintf(stderr,"[MGR Vulkan image allocation] extent=%ux%u format=%u samples=%u tiling=OPTIMAL memory_type=%u memory_flags=%08x bytes=%llu cpu_mapped=0 transient=%u\n",
                 spec.width,spec.height,uint32_t(spec.format),uint32_t(spec.samples),image.memory_type_index,image.memory_properties,
                 static_cast<unsigned long long>(req.size),spec.transient?1:0);
  check(vk.AllocateMemory(handle, &alloc, nullptr, &image.memory),
        "vkAllocateMemory(image)");
  check(vk.BindImageMemory(handle, image.handle, image.memory, 0),
        "vkBindImageMemory");
  VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view.image = image.handle;
  view.viewType = spec.cube ? (spec.layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE
                                                : VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
                            : (spec.layers == 1 ? VK_IMAGE_VIEW_TYPE_2D
                                                : VK_IMAGE_VIEW_TYPE_2D_ARRAY);
  view.format = spec.format;
  view.subresourceRange = {spec.aspects, 0, spec.mips, 0, spec.layers};
  check(vk.CreateImageView(handle, &view, nullptr, &image.view),
        "vkCreateImageView");
  if (mutable_srgb) {
    view.format = spec.srgb_format;
    check(vk.CreateImageView(handle, &view, nullptr, &image.srgb_view),
          "vkCreateImageView(sRGB)");
    view.format = spec.format;
  }
  auto c = spec.sampled_components;
  bool swizzle = c.r != VK_COMPONENT_SWIZZLE_IDENTITY ||
                 c.g != VK_COMPONENT_SWIZZLE_IDENTITY ||
                 c.b != VK_COMPONENT_SWIZZLE_IDENTITY ||
                 c.a != VK_COMPONENT_SWIZZLE_IDENTITY;
  if (swizzle && (spec.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
    view.components = c;
    check(vk.CreateImageView(handle, &view, nullptr, &image.sampled_view),
          "vkCreateImageView(sampled swizzle)");
    if (mutable_srgb) {
      view.format = spec.srgb_format;
      check(
          vk.CreateImageView(handle, &view, nullptr, &image.srgb_sampled_view),
          "vkCreateImageView(sRGB sampled swizzle)");
    }
  }
  return image;
}
Image::~Image() { reset(); }
Image::Image(Image &&i) noexcept { *this = std::move(i); }
Image &Image::operator=(Image &&i) noexcept {
  if (this != &i) {
    reset();
    owner = std::exchange(i.owner, nullptr);
    handle = std::exchange(i.handle, VK_NULL_HANDLE);
    view = std::exchange(i.view, VK_NULL_HANDLE);
    srgb_view = std::exchange(i.srgb_view, VK_NULL_HANDLE);
    sampled_view = std::exchange(i.sampled_view, VK_NULL_HANDLE);
    srgb_sampled_view = std::exchange(i.srgb_sampled_view, VK_NULL_HANDLE);
    memory = std::exchange(i.memory, VK_NULL_HANDLE);
    spec = i.spec;
    lazy = i.lazy;
    memory_type_index=i.memory_type_index;
    memory_properties=i.memory_properties;
  }
  return *this;
}
void Image::reset() noexcept {
  if (owner) {
    for (auto extra : {srgb_view, sampled_view, srgb_sampled_view})
      if (extra)
        owner->vk.DestroyImageView(owner->handle, extra, nullptr);
    if (view)
      owner->vk.DestroyImageView(owner->handle, view, nullptr);
    if (handle)
      owner->vk.DestroyImage(owner->handle, handle, nullptr);
    if (memory)
      owner->vk.FreeMemory(owner->handle, memory, nullptr);
  }
  owner = nullptr;
  handle = VK_NULL_HANDLE;
  view = VK_NULL_HANDLE;
  srgb_view = sampled_view = srgb_sampled_view = VK_NULL_HANDLE;
  memory = VK_NULL_HANDLE;
}
VkSampler Device::create_sampler(const VkSamplerCreateInfo &spec) {
  if (!caps.sampler_mirror_clamp &&
      (spec.addressModeU == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE ||
       spec.addressModeV == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE ||
       spec.addressModeW == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE))
    throw std::invalid_argument("samplerMirrorClampToEdge unavailable");
  if (spec.anisotropyEnable &&
      (!caps.anisotropy ||
       spec.maxAnisotropy > caps.properties.limits.maxSamplerAnisotropy))
    throw std::invalid_argument("Unsupported anisotropy");
  VkSampler sampler;
  check(vk.CreateSampler(handle, &spec, nullptr, &sampler), "vkCreateSampler");
  return sampler;
}
ShaderLayout Device::create_shader_layout() {
  ShaderLayout layout;
  layout.owner = this;
  std::array<VkDescriptorSetLayoutBinding, 4> uniforms{};
  for (uint32_t i = 0; i < 2; ++i)
    uniforms[i] = {
        i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
        i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, nullptr};
  uniforms[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                 VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  uniforms[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                 VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo info{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  info.bindingCount = uniforms.size();
  info.pBindings = uniforms.data();
  check(vk.CreateDescriptorSetLayout(handle, &info, nullptr, &layout.sets[0]),
        "vkCreateDescriptorSetLayout(constants)");
  for (uint32_t stage = 0; stage < 2; ++stage) {
    std::vector<VkDescriptorSetLayoutBinding> samplers(stage ? 16 : 4);
    for (uint32_t i = 0; i < samplers.size(); ++i)
      samplers[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                     stage ? VK_SHADER_STAGE_FRAGMENT_BIT
                           : VK_SHADER_STAGE_VERTEX_BIT,
                     nullptr};
    info.bindingCount = samplers.size();
    info.pBindings = samplers.data();
    check(vk.CreateDescriptorSetLayout(handle, &info, nullptr,
                                       &layout.sets[stage + 1]),
          "vkCreateDescriptorSetLayout(samplers)");
  }
  VkDescriptorSetLayoutBinding input{
      0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1,
      VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  info.bindingCount = 1;
  info.pBindings = &input;
  check(vk.CreateDescriptorSetLayout(handle, &info, nullptr, &layout.sets[3]),
        "vkCreateDescriptorSetLayout(color input)");
  VkPushConstantRange correction{
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 36};
  VkPipelineLayoutCreateInfo pipeline{
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pipeline.setLayoutCount = layout.sets.size();
  pipeline.pSetLayouts = layout.sets.data();
  pipeline.pushConstantRangeCount = 1;
  pipeline.pPushConstantRanges = &correction;
  check(vk.CreatePipelineLayout(handle, &pipeline, nullptr, &layout.handle),
        "vkCreatePipelineLayout");
  return layout;
}
ShaderLayout::~ShaderLayout() { reset(); }
ShaderLayout::ShaderLayout(ShaderLayout &&x) noexcept { *this = std::move(x); }
ShaderLayout &ShaderLayout::operator=(ShaderLayout &&x) noexcept {
  if (this != &x) {
    reset();
    owner = std::exchange(x.owner, nullptr);
    sets = x.sets;
    x.sets = {};
    handle = std::exchange(x.handle, VK_NULL_HANDLE);
  }
  return *this;
}
void ShaderLayout::reset() noexcept {
  if (owner) {
    if (handle)
      owner->vk.DestroyPipelineLayout(owner->handle, handle, nullptr);
    for (auto set : sets)
      if (set)
        owner->vk.DestroyDescriptorSetLayout(owner->handle, set, nullptr);
  }
  owner = nullptr;
  handle = VK_NULL_HANDLE;
  sets = {};
}
VkPipeline Device::create_pipeline(const PipelineSpec &spec) {
  if (!spec.render_pass || !spec.layout || spec.vertex.empty() ||
      spec.fragment.empty())
    throw std::invalid_argument("Incomplete graphics pipeline");
  if (spec.depth_clamp && !caps.depth_clamp)
    throw std::invalid_argument("depthClamp unavailable");
  if (spec.polygon_mode != VK_POLYGON_MODE_FILL && !caps.non_solid)
    throw std::invalid_argument("fillModeNonSolid unavailable");
  if (spec.blend.size() > caps.properties.limits.maxColorAttachments)
    throw std::invalid_argument("Too many color attachments");
  std::array<VkShaderModule, 2> modules{};
  try {
    std::vector<uint32_t> available_specializations;
    for (auto code : {spec.vertex, spec.fragment}) {
      if (code.size() < 5 || code[0] != 0x07230203)
        throw std::invalid_argument("Invalid SPIR-V header");
      for (size_t offset = 5; offset < code.size();) {
        uint32_t count = code[offset] >> 16, opcode = code[offset] & 0xffff;
        if (!count || count > code.size() - offset)
          throw std::invalid_argument("Invalid SPIR-V instruction extent");
        if (opcode == 17 && count == 2 && code[offset + 1] == 9 &&
            !caps.float16)
          throw std::invalid_argument("SPIR-V Float16 requires shaderFloat16");
        if (code.data() == spec.fragment.data() && opcode == 71 && count == 4 &&
            code[offset + 2] == 1)
          available_specializations.push_back(code[offset + 3]);
        offset += count;
      }
    }
    std::vector<VkSpecializationMapEntry> specialization_entries;
    std::vector<uint32_t> specialization_data;
    for (const auto &entry : spec.fragment_specialization) {
      if (std::find(available_specializations.begin(),
                    available_specializations.end(),
                    entry.id) == available_specializations.end())
        throw std::invalid_argument(
            "Requested fragment specialization absent from shader");
      if (std::any_of(
              specialization_entries.begin(), specialization_entries.end(),
              [&](const auto &old) { return old.constantID == entry.id; }))
        throw std::invalid_argument("Duplicate fragment specialization ID");
      specialization_entries.push_back(
          {entry.id,
           static_cast<uint32_t>(specialization_data.size() * sizeof(uint32_t)),
           sizeof(uint32_t)});
      specialization_data.push_back(entry.value);
    }
    VkSpecializationInfo specialization{};
    specialization.mapEntryCount = specialization_entries.size();
    specialization.pMapEntries = specialization_entries.data();
    specialization.dataSize = specialization_data.size() * sizeof(uint32_t);
    specialization.pData = specialization_data.data();
    std::array<std::span<const uint32_t>, 2> code = {spec.vertex,
                                                     spec.fragment};
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (uint32_t i = 0; i < 2; ++i) {
      if (code[i][0] != 0x07230203)
        throw std::invalid_argument("Invalid SPIR-V magic");
      VkShaderModuleCreateInfo info{
          VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      info.codeSize = code[i].size_bytes();
      info.pCode = code[i].data();
      check(vk.CreateShaderModule(handle, &info, nullptr, &modules[i]),
            "vkCreateShaderModule");
      stages[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      stages[i].stage =
          i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
      stages[i].module = modules[i];
      stages[i].pName = "main";
      if (i && !specialization_entries.empty())
        stages[i].pSpecializationInfo = &specialization;
    }
    VkPipelineVertexInputStateCreateInfo vertex{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex.vertexBindingDescriptionCount = spec.bindings.size();
    vertex.pVertexBindingDescriptions = spec.bindings.data();
    vertex.vertexAttributeDescriptionCount = spec.attributes.size();
    vertex.pVertexAttributeDescriptions = spec.attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = spec.topology;
    assembly.primitiveRestartEnable = spec.primitive_restart;
    VkPipelineViewportStateCreateInfo viewport{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = spec.depth_clamp;
    raster.polygonMode = spec.polygon_mode;
    raster.cullMode = spec.cull;
    raster.frontFace = spec.front_face;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = spec.samples;
    samples.alphaToCoverageEnable = spec.alpha_to_coverage;
    VkPipelineDepthStencilStateCreateInfo depth{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = spec.depth_test;
    depth.depthWriteEnable = spec.depth_write;
    depth.depthCompareOp = spec.depth_compare;
    depth.stencilTestEnable = spec.stencil_test;
    depth.front = spec.stencil_front;
    depth.back = spec.stencil_back;
    depth.maxDepthBounds = 1;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = spec.blend.size();
    blend.pAttachments = spec.blend.data();
    constexpr std::array dynamic = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo state{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    state.dynamicStateCount = dynamic.size();
    state.pDynamicStates = dynamic.data();
    VkGraphicsPipelineCreateInfo pipeline{
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline.stageCount = stages.size();
    pipeline.pStages = stages.data();
    pipeline.pVertexInputState = &vertex;
    pipeline.pInputAssemblyState = &assembly;
    pipeline.pViewportState = &viewport;
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &samples;
    pipeline.pDepthStencilState = &depth;
    pipeline.pColorBlendState = &blend;
    pipeline.pDynamicState = &state;
    pipeline.layout = spec.layout;
    pipeline.renderPass = spec.render_pass;
    pipeline.subpass = spec.subpass;
    VkPipeline result = VK_NULL_HANDLE;
    VkResult status = vk.CreateGraphicsPipelines(handle, pipeline_cache, 1,
                                                 &pipeline, nullptr, &result);
    if (status != VK_SUCCESS) {
      if (result)
        vk.DestroyPipeline(handle, result, nullptr);
      check(status, "vkCreateGraphicsPipelines");
    }
    for (auto module : modules)
      vk.DestroyShaderModule(handle, module, nullptr);
    return result;
  } catch (...) {
    for (auto module : modules)
      if (module)
        vk.DestroyShaderModule(handle, module, nullptr);
    throw;
  }
}
VkCommandBuffer Device::begin_commands() {
  VkCommandBufferAllocateInfo alloc{
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool = command_pool;
  alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc.commandBufferCount = 1;
  VkCommandBuffer command;
  check(vk.AllocateCommandBuffers(handle, &alloc, &command),
        "vkAllocateCommandBuffers");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VkResult status = vk.BeginCommandBuffer(command, &begin);
  if (status != VK_SUCCESS) {
    vk.FreeCommandBuffers(handle, command_pool, 1, &command);
    check(status, "vkBeginCommandBuffer");
  }
  return command;
}
void Device::submit(std::span<const VkSubmitInfo2> submissions, VkFence fence) {
  std::lock_guard lock(queue_mutex_);
  check(vk.QueueSubmit2(queue, submissions.size(), submissions.data(), fence),
        "vkQueueSubmit2");
}
VkResult Device::wait_idle() {
  std::lock_guard lock(queue_mutex_);
  return vk.DeviceWaitIdle(handle);
}
void Device::submit_and_wait(VkCommandBuffer command) {
  VkFence fence = VK_NULL_HANDLE;
  try {
    check(vk.EndCommandBuffer(command), "vkEndCommandBuffer");
    VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    check(vk.CreateFence(handle, &info, nullptr, &fence), "vkCreateFence");
    VkCommandBufferSubmitInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cmd.commandBuffer = command;
    VkSubmitInfo2 submission{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submission.commandBufferInfoCount = 1;
    submission.pCommandBufferInfos = &cmd;
    submit(std::span(&submission, 1), fence);
    check(vk.WaitForFences(handle, 1, &fence, VK_TRUE, UINT64_MAX),
          "vkWaitForFences");
  } catch (...) {
    if (fence) {
      wait_idle();
      vk.DestroyFence(handle, fence, nullptr);
    }
    vk.FreeCommandBuffers(handle, command_pool, 1, &command);
    throw;
  }
  vk.DestroyFence(handle, fence, nullptr);
  vk.FreeCommandBuffers(handle, command_pool, 1, &command);
}
void Device::image_barrier(VkCommandBuffer command, VkImage image,
                           VkImageSubresourceRange range, VkImageLayout before,
                           VkImageLayout after, VkPipelineStageFlags2 src_stage,
                           VkAccessFlags2 src_access,
                           VkPipelineStageFlags2 dst_stage,
                           VkAccessFlags2 dst_access) const {
  VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  barrier.srcStageMask = src_stage;
  barrier.srcAccessMask = src_access;
  barrier.dstStageMask = dst_stage;
  barrier.dstAccessMask = dst_access;
  barrier.oldLayout = before;
  barrier.newLayout = after;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex =
      VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = range;
  VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  info.imageMemoryBarrierCount = 1;
  info.pImageMemoryBarriers = &barrier;
  vk.CmdPipelineBarrier2(command, &info);
}
void Device::buffer_barrier(VkCommandBuffer command, VkBuffer buffer,
                            VkPipelineStageFlags2 src_stage,
                            VkAccessFlags2 src_access,
                            VkPipelineStageFlags2 dst_stage,
                            VkAccessFlags2 dst_access) const {
  VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
  barrier.srcStageMask = src_stage;
  barrier.srcAccessMask = src_access;
  barrier.dstStageMask = dst_stage;
  barrier.dstAccessMask = dst_access;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex =
      VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = buffer;
  barrier.size = VK_WHOLE_SIZE;
  VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  info.bufferMemoryBarrierCount = 1;
  info.pBufferMemoryBarriers = &barrier;
  vk.CmdPipelineBarrier2(command, &info);
}
std::string Device::describe_json() const {
  std::ostringstream s;
  const auto &p = caps.properties;
  s << "{\n  \"deviceName\": " << quoted(p.deviceName)
    << ",\n  \"vendorID\": " << p.vendorID
    << ",\n  \"deviceID\": " << p.deviceID
    << ",\n  \"apiVersion\": " << p.apiVersion
    << ",\n  \"driverVersion\": " << p.driverVersion
    << ",\n  \"shaderFloat16\": " << (caps.float16 ? "true" : "false")
    << ",\n  \"timelineSemaphore\": " << (caps.timeline ? "true" : "false")
    << ",\n  \"textureCompressionBC\": " << (caps.bc ? "true" : "false")
    << ",\n  \"textureCompressionASTC_LDR\": " << (caps.astc_ldr ? "true" : "false")
    << ",\n  \"textureCompressionASTC_HDR\": " << (caps.astc_hdr ? "true" : "false")
    << ",\n  \"maxColorAttachments\": " << p.limits.maxColorAttachments
    << ",\n  \"nonCoherentAtomSize\": " << p.limits.nonCoherentAtomSize
    << ",\n  \"memoryTypes\": [";
  for (uint32_t i = 0; i < caps.memory.memoryTypeCount; ++i) {
    if (i)
      s << ',';
    s << "{\"index\":" << i
      << ",\"heapIndex\":" << caps.memory.memoryTypes[i].heapIndex
      << ",\"flags\":" << caps.memory.memoryTypes[i].propertyFlags << '}';
  }
  s << "],\n  \"extensions\": [";
  for (size_t i = 0; i < caps.extensions.size(); ++i) {
    if (i)
      s << ',';
    s << quoted(caps.extensions[i].c_str());
  }
  s << "]\n}\n";
  return s.str();
}
Swapchain::Swapchain(Device &d, VkSurfaceKHR surface)
    : owner_(&d), surface_(surface) {
  if (!surface || !d.vk.CreateSwapchainKHR)
    throw std::invalid_argument("Presentation device and surface required");
  VkBool32 supported = VK_FALSE;
  check(d.vk.GetPhysicalDeviceSurfaceSupportKHR(d.physical, d.queue_family,
                                                surface, &supported),
        "vkGetPhysicalDeviceSurfaceSupportKHR");
  if (!supported)
    throw std::runtime_error(
        "Surface requires a different present queue; unsupported");
}
Swapchain::~Swapchain() { reset(); }
void Swapchain::reset() noexcept {
  for (auto view : views)
    owner_->vk.DestroyImageView(owner_->handle, view, nullptr);
  views.clear();
  images.clear();
  if (handle)
    owner_->vk.DestroySwapchainKHR(owner_->handle, handle, nullptr);
  handle = VK_NULL_HANDLE;
}
void Swapchain::recreate(uint32_t width, uint32_t height, bool vsync) {
  if (!width || !height)
    throw std::invalid_argument(
        "Minimized surface: defer swapchain recreation");
  auto &d = *owner_;
  VkSurfaceCapabilitiesKHR caps{};
  check(
      d.vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(d.physical, surface_, &caps),
      "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
  uint32_t count = 0;
  check(d.vk.GetPhysicalDeviceSurfaceFormatsKHR(d.physical, surface_, &count,
                                                nullptr),
        "vkGetPhysicalDeviceSurfaceFormatsKHR");
  std::vector<VkSurfaceFormatKHR> formats(count);
  check(d.vk.GetPhysicalDeviceSurfaceFormatsKHR(d.physical, surface_, &count,
                                                formats.data()),
        "vkGetPhysicalDeviceSurfaceFormatsKHR");
  if (formats.empty())
    throw std::runtime_error("Surface has no formats");
  VkSurfaceFormatKHR selected = formats[0];
  for (auto f : formats)
    if ((f.format == VK_FORMAT_B8G8R8A8_UNORM ||
         f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
        f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
      selected = f;
      break;
    }
  if (selected.format == VK_FORMAT_UNDEFINED)
    selected.format = VK_FORMAT_B8G8R8A8_UNORM;
  if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
    throw std::runtime_error("Surface cannot be a color attachment");
  check(d.vk.GetPhysicalDeviceSurfacePresentModesKHR(d.physical, surface_,
                                                     &count, nullptr),
        "vkGetPhysicalDeviceSurfacePresentModesKHR");
  std::vector<VkPresentModeKHR> modes(count);
  check(d.vk.GetPhysicalDeviceSurfacePresentModesKHR(d.physical, surface_,
                                                     &count, modes.data()),
        "vkGetPhysicalDeviceSurfacePresentModesKHR");
  modes.resize(count);
  const auto mode = select_present_mode(modes, vsync);
  VkExtent2D target = caps.currentExtent;
  if (target.width == UINT32_MAX) {
    target.width =
        std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
    target.height = std::clamp(height, caps.minImageExtent.height,
                               caps.maxImageExtent.height);
  }
  if (!target.width || !target.height)
    throw std::runtime_error("Surface currently minimized");
  uint32_t desired = std::max(2u, caps.minImageCount);
  if (caps.maxImageCount)
    desired = std::min(desired, caps.maxImageCount);
  VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  if (!(caps.supportedCompositeAlpha & alpha))
    alpha = static_cast<VkCompositeAlphaFlagBitsKHR>(
        1u << std::countr_zero(caps.supportedCompositeAlpha));
  VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  info.surface = surface_;
  info.minImageCount = desired;
  info.imageFormat = selected.format;
  info.imageColorSpace = selected.colorSpace;
  info.imageExtent = target;
  info.imageArrayLayers = 1;
  info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  transfer_destination =
      (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
  if (transfer_destination)
    info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.preTransform = caps.currentTransform;
  info.compositeAlpha = alpha;
  info.presentMode = mode;
  info.clipped = VK_TRUE;
  // Retire old frames before recreation. Vulkan may retire oldSwapchain even
  // when creation fails; failed recreation never reuses an old acquired image.
  info.oldSwapchain = handle;
  check(d.wait_idle(), "vkDeviceWaitIdle(recreate)");
  VkSwapchainKHR next = VK_NULL_HANDLE;
  std::vector<VkImageView> new_views;
  std::vector<VkImage> new_images;
  try {
    check(d.vk.CreateSwapchainKHR(d.handle, &info, nullptr, &next),
          "vkCreateSwapchainKHR");
    check(d.vk.GetSwapchainImagesKHR(d.handle, next, &count, nullptr),
          "vkGetSwapchainImagesKHR");
    new_images.resize(count);
    check(d.vk.GetSwapchainImagesKHR(d.handle, next, &count, new_images.data()),
          "vkGetSwapchainImagesKHR");
    new_images.resize(count);
    for (auto image : new_images) {
      VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.image = image;
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.format = selected.format;
      view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      VkImageView h;
      check(d.vk.CreateImageView(d.handle, &view, nullptr, &h),
            "vkCreateImageView(swapchain)");
      new_views.push_back(h);
    }
  } catch (...) {
    for (auto v : new_views)
      d.vk.DestroyImageView(d.handle, v, nullptr);
    if (next)
      d.vk.DestroySwapchainKHR(d.handle, next, nullptr);
    reset();
    throw;
  }
  reset();
  handle = next;
  images = std::move(new_images);
  views = std::move(new_views);
  format = selected.format;
  extent = target;
  present_mode = mode;
  requested_vsync = vsync;
  requested_image_count = desired;
  std::fprintf(stderr,
      "[MGR Vulkan SWAPCHAIN] extent=%ux%u format=%u requested_vsync=%u "
      "present_mode=%u mode_name=%s requested_images=%u actual_images=%zu "
      "surface_min_images=%u surface_max_images=%u\n",
      extent.width, extent.height, uint32_t(format), vsync ? 1u : 0u,
      uint32_t(present_mode), present_mode_name(present_mode), desired,
      images.size(), caps.minImageCount, caps.maxImageCount);
}
VkResult Swapchain::acquire(VkSemaphore available, uint32_t *index) {
  if (!available || !handle || !index)
    throw std::invalid_argument("Invalid acquire");
  return owner_->vk.AcquireNextImageKHR(owner_->handle, handle, UINT64_MAX,
                                        available, VK_NULL_HANDLE, index);
}
VkResult Swapchain::present(uint32_t index, VkSemaphore complete) {
  if (!complete || index >= images.size())
    throw std::invalid_argument("Invalid present");
  VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  info.waitSemaphoreCount = 1;
  info.pWaitSemaphores = &complete;
  info.swapchainCount = 1;
  info.pSwapchains = &handle;
  info.pImageIndices = &index;
  std::lock_guard lock(owner_->queue_mutex_);
  return owner_->vk.QueuePresentKHR(owner_->queue, &info);
}
} // namespace mgr::vulkan
