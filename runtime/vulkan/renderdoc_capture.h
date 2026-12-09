#pragma once
// Optional explicit App API control. This never loads/injects RenderDoc itself.
// External MIT-licensed dependency, fetched separately; never vendor game SDKs.
// Prepare with tools/prepare_renderdoc_header.py before building capture support.
#include "../../third_party/renderdoc/renderdoc_app.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

namespace mgr::vulkan {
class RenderDocCapture {
  static_assert(eRENDERDOC_API_Version_1_6_0 == 10600);
  RENDERDOC_API_1_6_0 *api_ = nullptr;
  void *module_ = nullptr;
  RENDERDOC_DevicePointer device_ = nullptr;
  std::string prefix_, request_;
  bool active_ = false;
  uint32_t before_ = 0;
  uint64_t start_frame_ = 0;
  static std::string env(const char *name) {
    const char *value = std::getenv(name);
    return value ? value : "";
  }
  static std::string quoted(const std::string &value) {
    std::string result = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char ch : value) {
      if (ch == '\\' || ch == '"') {
        result += '\\'; result += char(ch);
      } else if (ch < 32) {
        result += "\\u00"; result += hex[ch >> 4]; result += hex[ch & 15];
      } else result += char(ch);
    }
    return result + '"';
  }
  static bool private_path(const std::string &path) {
    auto home = env("HOME");
    if (home.empty() || path.empty() || path.front() != '/') return false;
    auto normalized = std::filesystem::path(path).lexically_normal().string();
    auto root = (std::filesystem::path(home) / "mgr-aot").lexically_normal().string() + '/';
    return normalized.starts_with(root);
  }
  void status(const char *event, uint64_t frame, const std::string &file = "") {
    std::string line = "{\"instrumented\":true,\"fps_acceptance\":false,\"event\":" +
        quoted(event) + ",\"frame\":" + std::to_string(frame) +
        ",\"start_frame\":" + std::to_string(start_frame_) +
        ",\"capture\":" + quoted(file) + "}\n";
    std::fprintf(stderr, "[MGR RenderDoc] %s", line.c_str());
    if (!prefix_.empty()) {
      int fd = ::open((prefix_ + ".status.jsonl").c_str(),
                      O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
      if (fd >= 0) {
        auto ignored = ::write(fd, line.data(), line.size());
        (void)ignored;
        ::close(fd);
      }
    }
  }
  bool api() {
    if (api_) return true;
    auto get = reinterpret_cast<pRENDERDOC_GetAPI>(
        dlsym(RTLD_DEFAULT, "RENDERDOC_GetAPI"));
    if (!get) {
      auto library = env("MGR_RENDERDOC_LIBRARY");
      module_ = dlopen(library.empty() ? "librenderdoc.so" : library.c_str(),
                       RTLD_NOW | RTLD_NOLOAD);
      if (module_)
        get = reinterpret_cast<pRENDERDOC_GetAPI>(dlsym(module_, "RENDERDOC_GetAPI"));
    }
    if (!get || !get(eRENDERDOC_API_Version_1_6_0,
                     reinterpret_cast<void **>(&api_))) {
      api_ = nullptr;
      if (module_) { dlclose(module_); module_ = nullptr; }
      return false;
    }
    // Intentionally leave capture options alone: no forced validation,
    // RefAllResources, callstacks or SaveAllInitials.
    api_->SetCaptureFilePathTemplate(prefix_.c_str());
    return true;
  }
public:
  explicit RenderDocCapture(void *instance) {
    request_ = env("MGR_RENDERDOC_REQUEST");
    if (request_.empty()) return;
    prefix_ = env("MGR_RENDERDOC_CAPTURE_PREFIX");
    if (!private_path(request_) || !private_path(prefix_)) {
      prefix_.clear(); request_.clear();
      status("invalid_private_paths", 0);
      return;
    }
    device_ = RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE(instance);
  }
  // Synthetic fixtures explicitly supply their own output path; no request
  // polling, no game assets, and no forced expensive capture options.
  RenderDocCapture(void *instance, const std::string &synthetic_prefix)
      : prefix_(synthetic_prefix) {
    if (!prefix_.empty())
      device_ = RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE(instance);
  }
  RenderDocCapture(const RenderDocCapture &) = delete;
  RenderDocCapture &operator=(const RenderDocCapture &) = delete;
  bool start(uint64_t frame) {
    if (prefix_.empty() || active_) return false;
    start_frame_ = frame;
    if (!api()) { status("api_unavailable", frame); return false; }
    if (api_->IsFrameCapturing()) {
      status("external_capture_active", frame); return false;
    }
    before_ = api_->GetNumCaptures();
    api_->StartFrameCapture(device_, nullptr);
    active_ = api_->IsFrameCapturing() != 0;
    status(active_ ? "started" : "start_failed", frame);
    return active_;
  }
  bool finish(uint64_t frame) {
    if (!active_) return false;
    active_ = false;
    if (!api_->EndFrameCapture(device_, nullptr)) {
      status("end_failed", frame); return false;
    }
    bool recorded = false;
    for (uint32_t i = before_; i < api_->GetNumCaptures(); ++i) {
      uint32_t size = 0;
      if (!api_->GetCapture(i, nullptr, &size, nullptr) || !size) continue;
      std::vector<char> path(size + 1, 0);
      if (api_->GetCapture(i, path.data(), &size, nullptr)) {
        std::error_code error;
        bool exists = std::filesystem::is_regular_file(path.data(), error);
        if (exists && !error && std::filesystem::file_size(path.data(), error) > 0 && !error) {
          status("saved", frame, path.data()); recorded = true;
        } else status("capture_reported_missing_file", frame, path.data());
      }
    }
    if (!recorded) status("end_succeeded_no_capture_reported", frame);
    return recorded;
  }
  // Caller has already retired the successful present and waited for GPU idle.
  void boundary(uint64_t frame) {
    if (request_.empty()) return; // zero filesystem checks when disabled
    if (active_) finish(frame);
    std::string claimed = request_ + ".consumed." + std::to_string(::getpid());
    if (::rename(request_.c_str(), claimed.c_str()) != 0) return;
    ::unlink(claimed.c_str()); // atomic consume, no repeated capture on failure
    start(frame + 1);
  }
  void discard() {
    if (active_) {
      active_ = false;
      bool ok = api_->DiscardFrameCapture(device_, nullptr) != 0;
      status(ok ? "discarded" : "discard_failed", start_frame_);
    }
  }
  ~RenderDocCapture() {
    discard();
    if (module_) dlclose(module_);
  }
};
} // namespace mgr::vulkan
