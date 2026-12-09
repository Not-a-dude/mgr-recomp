#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <limits>
#include <sched.h>
#include <span>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace mgr::vulkan {
struct CpuCapacity {
  int cpu = -1;
  uint64_t capacity = 0;
};

// Return the caller's original allowed set on absent, ambiguous or homogeneous
// information. Never introduce a CPU which the thread could not already use.
inline std::vector<int>
select_high_capacity_cpus(std::span<const CpuCapacity> capacities,
                          std::span<const int> allowed) {
  const std::vector<int> unchanged(allowed.begin(),allowed.end());
  if(allowed.size()<2) return unchanged;
  uint64_t minimum=std::numeric_limits<uint64_t>::max(),maximum=0;
  std::vector<CpuCapacity> verified;
  verified.reserve(allowed.size());
  for(size_t i=0;i<allowed.size();++i) {
    const int cpu=allowed[i];
    if(cpu<0||cpu>=CPU_SETSIZE||
       std::find(allowed.begin(),allowed.begin()+i,cpu)!=allowed.begin()+i)
      return unchanged;
    const CpuCapacity *found=nullptr;
    for(const auto &entry:capacities) if(entry.cpu==cpu) {
      if(found||!entry.capacity) return unchanged;
      found=&entry;
    }
    if(!found) return unchanged;
    verified.push_back(*found);
    minimum=std::min(minimum,found->capacity);
    maximum=std::max(maximum,found->capacity);
  }
  if(maximum<=minimum) return unchanged;
  std::vector<int> selected;
  for(const auto &entry:verified) if(entry.capacity==maximum) selected.push_back(entry.cpu);
  return selected;
}

struct PlacementResult {
  bool attempted = false, changed = false;
  int error = 0;
  pid_t tid = 0;
  std::vector<int> original, requested;
  const char *reason = "not evaluated";
};

// Optional policy is the owning renderer's decision. Call this only on its
// actual Present thread, after startup/worker creation: Linux descendants can
// inherit a creating thread's affinity. No other thread/process is inspected
// or changed. Errors before sched_setaffinity leave the mask untouched; a
// failed sched_setaffinity is atomic and leaves that thread's mask untouched.
inline PlacementResult prefer_high_capacity_current_thread() {
  PlacementResult result;
  result.tid=gettid();
  cpu_set_t original;
  CPU_ZERO(&original);
  if(sched_getaffinity(0,sizeof(original),&original)!=0) {
    result.error=errno;result.reason="sched_getaffinity failed";return result;
  }
  for(int cpu=0;cpu<CPU_SETSIZE;++cpu)
    if(CPU_ISSET(cpu,&original))result.original.push_back(cpu);
  result.requested=result.original;
  if(result.original.size()<2) {
    result.reason="fewer than two allowed CPUs";return result;
  }
  std::vector<CpuCapacity> capacities;
  capacities.reserve(result.original.size());
  for(int cpu:result.original) {
    const auto path="/sys/devices/system/cpu/cpu"+std::to_string(cpu)+"/cpu_capacity";
    std::ifstream file(path);
    if(!file) {
      result.error=ENOENT;result.reason="CPU capacity unavailable";return result;
    }
    uint64_t capacity=0;
    std::string token,extra;
    if(!(file>>token)||file>>extra||token.empty()||
       std::any_of(token.begin(),token.end(),[](char ch){return ch<'0'||ch>'9';})) {
      result.error=EINVAL;result.reason="invalid CPU capacity";return result;
    }
    for(char digit:token) {
      const uint64_t value=uint64_t(digit-'0');
      if(capacity>(std::numeric_limits<uint64_t>::max()-value)/10) {
        result.error=ERANGE;result.reason="CPU capacity overflow";return result;
      }
      capacity=capacity*10+value;
    }
    if(!capacity) {
      result.error=EINVAL;result.reason="zero CPU capacity";return result;
    }
    capacities.push_back({cpu,capacity});
  }
  result.requested=select_high_capacity_cpus(capacities,result.original);
  if(result.requested==result.original) {
    result.reason="allowed CPUs have no verified capacity difference";return result;
  }
  cpu_set_t selected;
  CPU_ZERO(&selected);
  for(int cpu:result.requested)CPU_SET(cpu,&selected);
  result.attempted=true;
  if(sched_setaffinity(0,sizeof(selected),&selected)!=0) {
    result.error=errno;result.reason="sched_setaffinity failed";return result;
  }
  result.changed=true;result.reason="current thread restricted to highest allowed capacity";
  return result;
}
} // namespace mgr::vulkan
