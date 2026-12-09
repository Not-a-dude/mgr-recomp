#include "thread_placement.h"
#include <cassert>
#include <exception>
#include <iostream>
#include <thread>

using namespace mgr::vulkan;
namespace {
std::vector<int> cpus(const cpu_set_t &set) {
  std::vector<int> result;
  for(int cpu=0;cpu<CPU_SETSIZE;++cpu)if(CPU_ISSET(cpu,&set))result.push_back(cpu);
  return result;
}
}
int main() {
  const std::vector<int> allowed{0,1,2,3,4,5,6,7};
  std::vector<CpuCapacity> capacities{{0,512},{1,512},{2,512},{3,512},
                                      {4,512},{5,512},{6,1024},{7,1024}};
  assert(select_high_capacity_cpus(capacities,allowed)==std::vector<int>({6,7}));
  assert(select_high_capacity_cpus(capacities,std::vector<int>{0,2,6})==std::vector<int>({6}));
  assert(select_high_capacity_cpus(capacities,std::vector<int>{0,1})==std::vector<int>({0,1}));
  assert(select_high_capacity_cpus(capacities,std::vector<int>{6,7})==std::vector<int>({6,7}));
  assert(select_high_capacity_cpus(capacities,std::vector<int>{0})==std::vector<int>({0}));
  assert(select_high_capacity_cpus(capacities,std::vector<int>{}).empty());
  auto missing=capacities;missing.pop_back();
  assert(select_high_capacity_cpus(missing,allowed)==allowed);
  auto duplicate=capacities;duplicate.push_back({6,2048});
  assert(select_high_capacity_cpus(duplicate,allowed)==allowed);
  auto zero=capacities;zero[2].capacity=0;
  assert(select_high_capacity_cpus(zero,allowed)==allowed);
  const std::vector<int> invalid{-1,6},repeated{0,0,6};
  assert(select_high_capacity_cpus(capacities,invalid)==invalid);
  assert(select_high_capacity_cpus(capacities,repeated)==repeated);
  auto extraneous=capacities;extraneous.push_back({8,65536});
  assert(select_high_capacity_cpus(extraneous,allowed)==std::vector<int>({6,7}));
  const std::vector<int> reversed{7,1,6,0};
  assert(select_high_capacity_cpus(capacities,reversed)==std::vector<int>({7,6}));

  // Exercise only a newly created test thread. Its full original mask is
  // restored even after a throwing assertion helper. Parent mask must never
  // change. One reserved CPU remains the maximum compute usage of this test.
  cpu_set_t parent;
  CPU_ZERO(&parent);
  assert(sched_getaffinity(0,sizeof(parent),&parent)==0);
  const auto parent_cpus=cpus(parent);
  assert(!parent_cpus.empty());
  const pid_t parent_tid=gettid();
  std::exception_ptr failure;
  std::thread worker([&] {
    cpu_set_t saved;
    CPU_ZERO(&saved);
    if(sched_getaffinity(0,sizeof(saved),&saved)!=0) {
      failure=std::make_exception_ptr(std::runtime_error("test worker getaffinity failed"));
      return;
    }
    bool restored=false;
    struct Restore {
      cpu_set_t &saved;
      bool &restored;
      ~Restore() {restored=sched_setaffinity(0,sizeof(saved),&saved)==0;}
    };
    {
      Restore restore{saved,restored};
      try {
        cpu_set_t one;
        CPU_ZERO(&one);CPU_SET(parent_cpus.front(),&one);
        if(sched_setaffinity(0,sizeof(one),&one)!=0)
          throw std::runtime_error("test worker restrict failed");
        const auto result=prefer_high_capacity_current_thread();
        if(result.tid==parent_tid||result.tid!=gettid()||result.attempted||
           result.changed||result.error||result.original!=std::vector<int>{parent_cpus.front()}||
           result.requested!=result.original)
          throw std::runtime_error("single-CPU current-thread placement should be a no-op");
        cpu_set_t actual;
        CPU_ZERO(&actual);
        if(sched_getaffinity(0,sizeof(actual),&actual)!=0||cpus(actual)!=result.original)
          throw std::runtime_error("helper broadened allowed current-thread affinity");
      }catch(...) {failure=std::current_exception();}
    }
    if(!restored) {
      failure=std::make_exception_ptr(std::runtime_error("test worker affinity restoration failed"));
      return;
    }
    cpu_set_t restored_set;
    CPU_ZERO(&restored_set);
    if(sched_getaffinity(0,sizeof(restored_set),&restored_set)!=0||cpus(restored_set)!=cpus(saved))
      failure=std::make_exception_ptr(std::runtime_error("test worker restored mask differs"));
  });
  worker.join();
  if(failure)std::rethrow_exception(failure);
  cpu_set_t parent_after;
  CPU_ZERO(&parent_after);
  assert(sched_getaffinity(0,sizeof(parent_after),&parent_after)==0);
  assert(cpus(parent_after)==parent_cpus);
  std::cout<<"Thread placement: highest verified allowed capacity only; absent/zero/"
             "duplicate/homogeneous guards; real own-thread no-op, always restored, "
             "parent unchanged: PASS\n";
}
