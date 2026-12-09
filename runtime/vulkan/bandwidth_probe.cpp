// Standalone ordered Vulkan buffer-copy diagnostic; no images, game or WSI.
#include "backend.h"
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <nlohmann/json.hpp>
#include <optional>

using namespace mgr::vulkan;
using Json = nlohmann::json;
namespace {
struct Allocation {
  Buffer buffer;
  uint32_t memory_type = 0;
};
Allocation allocate(Device &device, VkDeviceSize bytes,
                    std::optional<uint32_t> requested_memory_type) {
  Allocation allocation;
  auto &buffer = allocation.buffer;
  buffer.owner = &device;
  buffer.size = bytes;
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = bytes;
  info.usage =
      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(device.vk.CreateBuffer(device.handle, &info, nullptr, &buffer.handle),
        "vkCreateBuffer(bandwidth)");
  VkMemoryRequirements requirements{};
  device.vk.GetBufferMemoryRequirements(device.handle, buffer.handle,
                                        &requirements);
  // Two allocations only: CPU initialization/verification require mapping the
  // actual device-local buffers. Unsupported discrete memory configurations
  // fail explicitly rather than adding a third staging buffer.
  constexpr VkMemoryPropertyFlags required =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  if (requested_memory_type) {
    uint32_t index = *requested_memory_type;
    if (index >= device.caps.memory.memoryTypeCount || index >= 32 ||
        !(requirements.memoryTypeBits & (uint32_t(1) << index)) ||
        (device.caps.memory.memoryTypes[index].propertyFlags & required) !=
            required)
      throw std::invalid_argument(
          "Pinned memory type " + std::to_string(index) +
          " is incompatible with this buffer or DEVICE_LOCAL|HOST_VISIBLE");
    allocation.memory_type = index;
  } else {
    allocation.memory_type =
        device.memory_type(requirements.memoryTypeBits, required,
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                               VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  }
  buffer.properties =
      device.caps.memory.memoryTypes[allocation.memory_type].propertyFlags;
  buffer.allocation_size = requirements.size;
  VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  memory.allocationSize = requirements.size;
  memory.memoryTypeIndex = allocation.memory_type;
  check(
      device.vk.AllocateMemory(device.handle, &memory, nullptr, &buffer.memory),
      "vkAllocateMemory(bandwidth)");
  check(device.vk.BindBufferMemory(device.handle, buffer.handle, buffer.memory,
                                   0),
        "vkBindBufferMemory(bandwidth)");
  check(device.vk.MapMemory(device.handle, buffer.memory, 0, VK_WHOLE_SIZE, 0,
                            &buffer.mapped),
        "vkMapMemory(bandwidth)");
  return allocation;
}
uint32_t pattern(uint64_t word) {
  uint32_t value = uint32_t(word) ^ 0x6d677231u;
  value ^= value >> 16;
  value *= 0x7feb352du;
  value ^= value >> 15;
  value *= 0x846ca68bu;
  return value ^ (value >> 16);
}
using Scratch = std::array<uint32_t, 16384>;
void initialize(Buffer &buffer, bool complement, Scratch &scratch) {
  for (VkDeviceSize offset = 0; offset < buffer.size;
       offset += sizeof(scratch)) {
    size_t count =
        size_t(std::min<VkDeviceSize>(sizeof(scratch), buffer.size - offset)) /
        4;
    for (size_t i = 0; i < count; ++i) {
      uint32_t value = pattern(offset / 4 + i);
      scratch[i] = complement ? ~value : value;
    }
    buffer.write(offset, std::as_bytes(std::span(scratch).first(count)));
  }
}
uint64_t verify(Buffer &buffer, Scratch &scratch) {
  uint64_t checksum = 0xcbf29ce484222325ull;
  for (VkDeviceSize offset = 0; offset < buffer.size;
       offset += sizeof(scratch)) {
    size_t count =
        size_t(std::min<VkDeviceSize>(sizeof(scratch), buffer.size - offset)) /
        4;
    buffer.read(offset,
                std::as_writable_bytes(std::span(scratch).first(count)));
    for (size_t i = 0; i < count; ++i) {
      if (scratch[i] != pattern(offset / 4 + i))
        throw std::runtime_error("GPU buffer contents differ at byte " +
                                 std::to_string(offset + 4 * i));
      checksum = (checksum ^ scratch[i]) * 0x100000001b3ull;
    }
  }
  return checksum;
}
Json allocation_json(const Allocation &allocation, const Device &device) {
  const auto &buffer = allocation.buffer;
  Json names = Json::array();
  for (auto [bit, name] :
       {std::pair{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "DEVICE_LOCAL"},
        std::pair{VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "HOST_VISIBLE"},
        std::pair{VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "HOST_COHERENT"},
        std::pair{VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "HOST_CACHED"},
        std::pair{VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, "LAZILY_ALLOCATED"}})
    if (buffer.properties & bit)
      names.push_back(name);
  uint32_t heap =
      device.caps.memory.memoryTypes[allocation.memory_type].heapIndex;
  return {{"bytes", buffer.size},
          {"allocation_bytes", buffer.allocation_size},
          {"memory_type", allocation.memory_type},
          {"memory_flags", buffer.properties},
          {"memory_flag_names", names},
          {"heap_index", heap},
          {"heap_bytes", device.caps.memory.memoryHeaps[heap].size},
          {"cpu_mapped", buffer.mapped != nullptr}};
}
struct QueryPool {
  Device &device;
  VkQueryPool handle = VK_NULL_HANDLE;
  ~QueryPool() {
    if (handle)
      device.vk.DestroyQueryPool(device.handle, handle, nullptr);
  }
};
uint32_t argument(const std::string &text, uint32_t maximum,
                  uint32_t minimum = 1) {
  size_t end = 0;
  auto value = std::stoull(text, &end);
  if (end != text.size() || value < minimum || value > maximum)
    throw std::invalid_argument("Numeric argument outside supported bound");
  return uint32_t(value);
}
} // namespace
int main(int argc, char **argv) {
  std::optional<uint32_t> requested_memory_type;
  try {
    uint32_t mib = 32, rounds = 8;
    for (int i = 1; i < argc; ++i) {
      std::string option = argv[i];
      if (option == "--help") {
        std::cout << "Usage: mgr_vulkan_bandwidth_probe [--mib 1..128] "
                     "[--rounds 1..64] [--memory-type 0..31]\n";
        return 0;
      }
      if (i + 1 >= argc)
        throw std::invalid_argument("Missing option value");
      if (option == "--mib")
        mib = argument(argv[++i], 128);
      else if (option == "--rounds")
        rounds = argument(argv[++i], 64);
      else if (option == "--memory-type")
        requested_memory_type = argument(argv[++i], 31, 0);
      else
        throw std::invalid_argument("Unknown option: " + option);
    }
    Device device;
    if (!device.caps.timestamp_valid_bits)
      throw std::runtime_error("Selected queue has no GPU timestamp support");
    VkDeviceSize bytes = VkDeviceSize(mib) * 1024 * 1024;
    auto a = allocate(device, bytes, requested_memory_type),
         b = allocate(device, bytes, requested_memory_type);
    Scratch scratch{};
    initialize(a.buffer, false, scratch);
    initialize(b.buffer, true, scratch);
    QueryPool query{device};
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = 2;
    check(
        device.vk.CreateQueryPool(device.handle, &info, nullptr, &query.handle),
        "vkCreateQueryPool(bandwidth)");
    auto command = device.begin_commands();
    device.vk.CmdResetQueryPool(command, query.handle, 0, 2);
    for (auto *buffer : {&a.buffer, &b.buffer})
      device.buffer_barrier(
          command, buffer->handle, VK_PIPELINE_STAGE_2_HOST_BIT,
          VK_ACCESS_2_HOST_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    device.vk.CmdWriteTimestamp2(command, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                                 query.handle, 0);
    VkBufferCopy region{0, 0, bytes};
    for (uint32_t i = 0; i < rounds; ++i) {
      auto &source = (i % 2) ? b.buffer : a.buffer;
      auto &destination = (i % 2) ? a.buffer : b.buffer;
      device.vk.CmdCopyBuffer(command, source.handle, destination.handle, 1,
                              &region);
      if (i + 1 < rounds) {
        device.buffer_barrier(
            command, destination.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
        device.buffer_barrier(
            command, source.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT);
      }
    }
    for (auto *buffer : {&a.buffer, &b.buffer})
      device.buffer_barrier(
          command, buffer->handle, VK_PIPELINE_STAGE_2_COPY_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    device.vk.CmdWriteTimestamp2(
        command, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, query.handle, 1);
    auto wall_start = std::chrono::steady_clock::now();
    device.submit_and_wait(command);
    auto wall_end = std::chrono::steady_clock::now();
    std::array<uint64_t, 2> timestamp{};
    check(device.vk.GetQueryPoolResults(
              device.handle, query.handle, 0, 2, sizeof(timestamp),
              timestamp.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT),
          "vkGetQueryPoolResults(bandwidth)");
    uint64_t mask = device.caps.timestamp_valid_bits >= 64
                        ? UINT64_MAX
                        : (uint64_t(1) << device.caps.timestamp_valid_bits) - 1;
    uint64_t ticks = (timestamp[1] - timestamp[0]) & mask;
    double seconds =
        double(ticks) * device.caps.properties.limits.timestampPeriod * 1e-9;
    if (seconds <= 0)
      throw std::runtime_error("GPU timestamp interval is zero");
    auto verification_start = std::chrono::steady_clock::now();
    uint64_t checksum_a = verify(a.buffer, scratch),
             checksum_b = verify(b.buffer, scratch);
    auto verification_end = std::chrono::steady_clock::now();
    uint64_t payload = uint64_t(bytes) * rounds, traffic = payload * 2;
    Json output{
        {"probe", "ordered_native_vulkan_buffer_copy"},
        {"requested_memory_type",
         requested_memory_type ? Json(*requested_memory_type) : Json(nullptr)},
        {"device", device.caps.properties.deviceName},
        {"queue_family", device.queue_family},
        {"mib_per_buffer", mib},
        {"rounds", rounds},
        {"gpu_buffer_count", 2},
        {"cpu_scratch_bytes", sizeof(scratch)},
        {"buffers",
         Json::array({allocation_json(a, device), allocation_json(b, device)})},
        {"gpu_timestamp_valid_bits", device.caps.timestamp_valid_bits},
        {"gpu_timestamp_period_ns",
         device.caps.properties.limits.timestampPeriod},
        {"gpu_ticks", ticks},
        {"gpu_copy_and_barriers_ms", seconds * 1000},
        {"wall_submit_and_wait_ms",
         std::chrono::duration<double, std::milli>(wall_end - wall_start)
             .count()},
        {"verification_ms", std::chrono::duration<double, std::milli>(
                                verification_end - verification_start)
                                .count()},
        {"copy_payload_bytes", payload},
        {"read_plus_write_bytes", traffic},
        {"copy_payload_GBps", double(payload) * 1e-9 / seconds},
        {"copy_read_plus_write_GBps", double(traffic) * 1e-9 / seconds},
        {"verified_bytes", uint64_t(bytes) * 2},
        {"checksum_a", checksum_a},
        {"checksum_b", checksum_b},
        {"verification", "both_full_buffers_match_deterministic_pattern"},
        {"measurement_scope",
         "VkCmdCopyBuffer plus ordered RAW/WAR and host visibility barriers"},
        {"game_fps_measured", false},
        {"graphics_render_bandwidth_measured", false}};
    std::cout << output.dump(2) << '\n';
    return 0;
  } catch (const std::exception &e) {
    std::cerr << Json{{"probe", "ordered_native_vulkan_buffer_copy"},
                      {"requested_memory_type",
                       requested_memory_type ? Json(*requested_memory_type)
                                             : Json(nullptr)},
                      {"error", e.what()}}
                     .dump()
              << '\n';
    return 1;
  }
}
