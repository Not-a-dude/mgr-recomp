#include "game_presenter.h"
#include "renderdoc_capture.h"
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vulkan/vulkan_xlib.h>

namespace mgr::vulkan {
struct GamePresenter::Impl {
  Device &d;
  RenderDocCapture capture;
  void *library = nullptr;
  Display *display = nullptr;
  Window window = 0;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  std::unique_ptr<Swapchain> swapchain;
  VkSemaphore available = VK_NULL_HANDLE;
  std::vector<VkSemaphore> complete;
  VkFence present_fence = VK_NULL_HANDLE;
  bool present_fence_pending = false;
  VkCommandBuffer present_cmd = VK_NULL_HANDLE;
  std::vector<bool> initialized;
  decltype(&XOpenDisplay) open = nullptr;
  decltype(&XCloseDisplay) close = nullptr;
  decltype(&XDefaultRootWindow) root = nullptr;
  decltype(&XQueryTree) tree = nullptr;
  decltype(&XFetchName) name = nullptr;
  decltype(&XGetWindowAttributes) attributes = nullptr;
  decltype(&XFree) free = nullptr;
  decltype(&XInternAtom) atom = nullptr;
  decltype(&XChangeProperty) property = nullptr;
  decltype(&XFlush) flush = nullptr;
  uint64_t frames = 0, epoch_frames = 0;
  const bool cpu_phases = [] {
    const char *value=std::getenv("MGR_NATIVE_CPU_PHASES");
    return value && std::strcmp(value,"0")!=0;
  }();
  PresenterStats stats{};
  std::chrono::steady_clock::time_point epoch{}, last{};
  std::vector<double> intervals;
  std::ofstream log;
  template <class T> T symbol(const char *name) {
    auto result = reinterpret_cast<T>(dlsym(library, name));
    if (!result)
      throw std::runtime_error(std::string("Missing native X11 symbol ") +
                               name);
    return result;
  }
  explicit Impl(Device &device) : d(device), capture(device.instance) {
    library = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!library)
      throw std::runtime_error("Native libX11.so.6 unavailable");
    open = symbol<decltype(open)>("XOpenDisplay");
    close = symbol<decltype(close)>("XCloseDisplay");
    root = symbol<decltype(root)>("XDefaultRootWindow");
    tree = symbol<decltype(tree)>("XQueryTree");
    name = symbol<decltype(name)>("XFetchName");
    attributes = symbol<decltype(attributes)>("XGetWindowAttributes");
    free = symbol<decltype(free)>("XFree");
    atom = symbol<decltype(atom)>("XInternAtom");
    property = symbol<decltype(property)>("XChangeProperty");
    flush = symbol<decltype(flush)>("XFlush");
    display = open(nullptr);
    if (!display)
      throw std::runtime_error("Cannot open inherited game X11 DISPLAY");
    if (const char *path = std::getenv("MGR_NATIVE_FPS_LOG"))
      log.open(path, std::ios::app);
  }
  ~Impl() {
    d.wait_idle();
    present_fence_pending = false;
    capture.discard();
    swapchain.reset();
    if (available)
      d.vk.DestroySemaphore(d.handle, available, nullptr);
    for (auto sem : complete)
      if (sem)
        d.vk.DestroySemaphore(d.handle, sem, nullptr);
    if (present_fence)
      d.vk.DestroyFence(d.handle, present_fence, nullptr);
    if (present_cmd)
      d.vk.FreeCommandBuffers(d.handle, d.command_pool, 1, &present_cmd);
    if (surface)
      d.vk.DestroySurfaceKHR(d.instance, surface, nullptr);
    if (display)
      close(display);
    if (library)
      dlclose(library);
  }
  Window find(Window parent, unsigned depth = 0) {
    if (depth > 4)
      return 0;
    char *title = nullptr;
    if (name(display, parent, &title) && title) {
      std::string text = title;
      free(title);
      std::transform(text.begin(), text.end(), text.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      if (text.find("metal gear") != std::string::npos) {
        XWindowAttributes a{};
        if (attributes(display, parent, &a) && a.width > 100 && a.height > 100)
          return parent;
      }
    }
    Window r, p, *children = nullptr;
    unsigned count = 0;
    Window result = 0;
    if (tree(display, parent, &r, &p, &children, &count)) {
      for (unsigned i = 0; i < count && !result; ++i)
        result = find(children[i], depth + 1);
      if (children)
        free(children);
    }
    return result;
  }
  void set_window(uint32_t xid, uint32_t hwnd, uint32_t width,
                  uint32_t height) {
    Window selected = xid;
    if (!selected) {
      for (unsigned i = 0; i < 20 && !selected; ++i) {
        selected = find(root(display));
        if (!selected)
          std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
    }
    if (!selected)
      throw std::runtime_error("No actual MGR X11 window found; HWND=" +
                               std::to_string(hwnd));
    // This direct private Proton route has no Steam overlay to tag the X11
    // window. Gamescope otherwise keeps compositing the Steam UI instead of
    // the real game. Only tag this selected game's window, never global focus.
    if(const char *appid=std::getenv("SteamAppId"); appid && std::string(appid)=="235460") {
      unsigned long steam_game=235460;
      property(display,selected,atom(display,"STEAM_GAME",False),XA_CARDINAL,32,
               PropModeReplace,reinterpret_cast<const unsigned char *>(&steam_game),1);
      flush(display);
    }
    if (selected == window && surface) {
      resize(width, height);
      return;
    }
    check(d.wait_idle(), "vkDeviceWaitIdle(change window)");
    present_fence_pending = false;
    swapchain.reset();
    if (surface)
      d.vk.DestroySurfaceKHR(d.instance, surface, nullptr);
    surface = VK_NULL_HANDLE;
    auto create = reinterpret_cast<PFN_vkCreateXlibSurfaceKHR>(
        d.instance_proc("vkCreateXlibSurfaceKHR"));
    if (!create)
      throw std::runtime_error("vkCreateXlibSurfaceKHR unavailable");
    VkXlibSurfaceCreateInfoKHR info{
        VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
    info.dpy = display;
    info.window = selected;
    check(create(d.instance, &info, nullptr, &surface),
          "vkCreateXlibSurfaceKHR(real game window)");
    window = selected;
    swapchain = std::make_unique<Swapchain>(d, surface);
    resize(width, height);
    if (!available) {
      VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      check(d.vk.CreateSemaphore(d.handle, &semaphore, nullptr, &available),
            "vkCreateSemaphore(acquire)");
    }
    if (!present_fence) {
      VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      check(d.vk.CreateFence(d.handle, &fence_info, nullptr, &present_fence),
            "vkCreateFence(present)");
    }
    std::fprintf(
        stderr,
        "[MGR Vulkan WSI] XID=%lx HWND=%x actual swapchain=%ux%u format=%u\n",
        window, hwnd, swapchain->extent.width, swapchain->extent.height,
        swapchain->format);
  }
  void wait_present_fence() {
    if (!present_fence_pending)
      return;
    check(d.vk.WaitForFences(d.handle, 1, &present_fence, VK_TRUE, UINT64_MAX),
          "vkWaitForFences(present)");
    present_fence_pending = false;
  }
  void resize(uint32_t width, uint32_t height) {
    if (!swapchain)
      return;
    wait_present_fence();
    XWindowAttributes a{};
    if (attributes(display, window, &a)) {
      if (!width)
        width = a.width;
      if (!height)
        height = a.height;
    }
    swapchain->recreate(width, height, false);
    if (!swapchain->transfer_destination)
      throw std::runtime_error("Actual surface lacks TRANSFER_DST; native "
                               "composition path required");
    initialized.assign(swapchain->images.size(), false);
    for (auto sem : complete)
      if (sem)
        d.vk.DestroySemaphore(d.handle, sem, nullptr);
    complete.assign(swapchain->images.size(), VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto &sem : complete)
      check(d.vk.CreateSemaphore(d.handle, &semaphore, nullptr, &sem),
            "vkCreateSemaphore(present)");
  }
  void present(const Image &source, bool instrumented) {
    if (!swapchain)
      throw std::runtime_error("Present before native WSI initialization");
    using Clock=std::chrono::steady_clock;
    const bool sampled=cpu_phases && frames%120==0;
    auto stamp=[&] {return sampled?Clock::now():Clock::time_point{};};
    auto elapsed=[](Clock::time_point begin,Clock::time_point end) {
      return std::chrono::duration<double,std::milli>(end-begin).count();
    };
    PresenterStats sample;
    sample.sampled=sampled;sample.instrumented=instrumented;
    sample.frame=frames+1;
    const auto entered=stamp();
    wait_present_fence();
    const auto fence_done=stamp();
    auto acquire_begin=fence_done;
    uint32_t index = 0;
    VkResult status = swapchain->acquire(available, &index);
    auto acquired=stamp();
    if(sampled) sample.acquire_ms=elapsed(acquire_begin,acquired);
    if (status == VK_ERROR_OUT_OF_DATE_KHR) {
      const auto recreate_begin=stamp();
      resize(source.spec.width, source.spec.height);
      acquire_begin=stamp();
      if(sampled) sample.recreate_ms+=elapsed(recreate_begin,acquire_begin);
      sample.recreated=true;
      status = swapchain->acquire(available, &index);
      acquired=stamp();
      if(sampled) sample.acquire_ms+=elapsed(acquire_begin,acquired);
    }
    sample.acquire_status=status;
    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
      check(status, "vkAcquireNextImageKHR");
    VkCommandBuffer command = present_cmd;
    if (!command) {
      present_cmd = d.begin_commands();
      command = present_cmd;
    } else {
      check(d.vk.ResetCommandBuffer(command, 0), "vkResetCommandBuffer(present)");
      VkCommandBufferBeginInfo begin{
          VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(d.vk.BeginCommandBuffer(command, &begin),
            "vkBeginCommandBuffer(present)");
    }
    bool can_copy = source.spec.width == swapchain->extent.width &&
                    source.spec.height == swapchain->extent.height &&
                    source.spec.format == swapchain->format &&
                    source.spec.samples == VK_SAMPLE_COUNT_1_BIT;
    VkPipelineStageFlags2 transfer_stage =
        can_copy ? VK_PIPELINE_STAGE_2_COPY_BIT : VK_PIPELINE_STAGE_2_BLIT_BIT;
    d.image_barrier(command, swapchain->images[index],
                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    initialized[index] ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                                       : VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, transfer_stage,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (can_copy) {
      VkImageCopy copy{};
      copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      copy.dstSubresource = copy.srcSubresource;
      copy.extent = {source.spec.width, source.spec.height, 1};
      d.vk.CmdCopyImage(command, source.handle,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        swapchain->images[index],
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    } else {
      VkImageBlit blit{};
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.dstSubresource = blit.srcSubresource;
      blit.srcOffsets[1] = {int32_t(source.spec.width),
                            int32_t(source.spec.height), 1};
      blit.dstOffsets[1] = {int32_t(swapchain->extent.width),
                            int32_t(swapchain->extent.height), 1};
      d.vk.CmdBlitImage(
          command, source.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          swapchain->images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
          &blit, VK_FILTER_NEAREST);
    }
    d.image_barrier(
        command, swapchain->images[index],
        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        transfer_stage, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE);
    check(d.vk.EndCommandBuffer(command), "vkEndCommandBuffer(present)");
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = available;
    wait.stageMask = transfer_stage;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = complete[index];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cmd.commandBuffer = command;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &wait;
    submit.signalSemaphoreInfoCount = 1;
    submit.pSignalSemaphoreInfos = &signal;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmd;
    check(d.vk.ResetFences(d.handle, 1, &present_fence),
          "vkResetFences(present)");
    const auto recorded=stamp();
    d.submit(std::span(&submit, 1), present_fence);
    const auto submitted=stamp();
    present_fence_pending = true;
    status = swapchain->present(index, complete[index]);
    const auto presented=stamp();
    sample.present_status=status;
    // Record the mode/images used for this call, before any recreation.
    sample.present_mode=swapchain->present_mode;
    sample.image_count=uint32_t(swapchain->images.size());
    initialized[index] = true;
    if (status == VK_ERROR_OUT_OF_DATE_KHR || status == VK_SUBOPTIMAL_KHR) {
      const auto recreate_begin=stamp();
      resize(source.spec.width, source.spec.height);
      if(sampled) sample.recreate_ms+=elapsed(recreate_begin,stamp());
      sample.recreated=true;
    } else
      check(status, "vkQueuePresentKHR");
    if(sampled) {
      sample.prior_fence_ms=elapsed(entered,fence_done);
      sample.record_ms=elapsed(acquired,recorded);
      // Both Device::submit and Swapchain::present serialize queue access with
      // their existing mutex. These wall spans include any queue-mutex wait;
      // they do not pretend to measure GPU execution or the driver alone.
      sample.submit_ms=elapsed(recorded,submitted);
      sample.queue_present_ms=elapsed(submitted,presented);
      sample.total_ms=elapsed(entered,stamp());
      std::fprintf(stderr,
          "[MGR Vulkan PRESENTER] frame=%llu instrumented=%u sampled=1 "
          "wait_present_fence_wall_ms=%.3f acquire_wall_ms=%.3f "
          "record_wall_ms=%.3f submit_wall_ms=%.3f queue_present_wall_ms=%.3f "
          "recreate_wall_ms=%.3f total_wall_ms=%.3f recreated=%u "
          "present_mode=%u mode_name=%s images=%u acquire_status=%d present_status=%d "
          "queue_calls_include_mutex_wait=1\n",
          (unsigned long long)sample.frame, sample.instrumented?1u:0u,
          sample.prior_fence_ms,sample.acquire_ms,sample.record_ms,
          sample.submit_ms,sample.queue_present_ms,sample.recreate_ms,
          sample.total_ms,sample.recreated?1u:0u,uint32_t(sample.present_mode),
          present_mode_name(sample.present_mode),sample.image_count,
          int(sample.acquire_status),int(sample.present_status));
    }
    stats=sample;
    auto now = std::chrono::steady_clock::now();
    ++frames;
    if (status == VK_SUCCESS || status == VK_SUBOPTIMAL_KHR)
      capture.boundary(frames);
    if (last.time_since_epoch().count())
      intervals.push_back(
          std::chrono::duration<double, std::milli>(now - last).count());
    last = now;
    if (!epoch.time_since_epoch().count()) {
      epoch = now;
      epoch_frames = frames;
    }
    double seconds = std::chrono::duration<double>(now - epoch).count();
    if (seconds >= 1) {
      auto sorted = intervals;
      std::sort(sorted.begin(), sorted.end());
      double p95 = sorted.empty()
                       ? 0
                       : sorted[std::min(sorted.size() - 1,
                                         size_t(sorted.size() * .95))];
      double fps = (frames - epoch_frames) / seconds;
      std::fprintf(stderr,
                   "[MGR Vulkan FPS] frame=%llu fps=%.2f p95_ms=%.2f "
                   "source=%ux%u surface=%ux%u\n",
                   (unsigned long long)frames, fps, p95, source.spec.width,
                   source.spec.height, swapchain->extent.width,
                   swapchain->extent.height);
      if (log) {
        log << "{\"frame\":" << frames << ",\"fps\":" << fps
            << ",\"p95_ms\":" << p95
            << ",\"source_width\":" << source.spec.width
            << ",\"source_height\":" << source.spec.height
            << ",\"surface_width\":" << swapchain->extent.width
            << ",\"surface_height\":" << swapchain->extent.height << "}\n";
        log.flush();
      }
      epoch = now;
      epoch_frames = frames;
      intervals.clear();
    }
  }
};
GamePresenter::GamePresenter(Device &d) : impl_(std::make_unique<Impl>(d)) {}
GamePresenter::~GamePresenter() = default;
void GamePresenter::window(uint32_t x, uint32_t h, uint32_t w, uint32_t v) {
  impl_->set_window(x, h, w, v);
}
void GamePresenter::resize(uint32_t w, uint32_t h) { impl_->resize(w, h); }
void GamePresenter::present(const Image &i, bool instrumented) {
  impl_->present(i,instrumented);
}
PresenterStats GamePresenter::last_stats() const { return impl_->stats; }
uint64_t GamePresenter::frames() const { return impl_->frames; }
} // namespace mgr::vulkan
