#include "guest_memory.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
using namespace mgr::arm64;
static void check(bool ok) { if(!ok) throw std::runtime_error("Host map snapshot check failed"); }
int main() {
 try {
  const size_t page=static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void *owner=MAP_FAILED;
  for(uintptr_t pc=0x31000000;pc<0x40000000;pc+=0x1000000) {
   owner=mmap(reinterpret_cast<void*>(pc),page*3,PROT_READ|PROT_WRITE,
              MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
   if(owner!=MAP_FAILED) { check(reinterpret_cast<uintptr_t>(owner)==pc); break; }
  }
  check(owner!=MAP_FAILED); const auto pc=static_cast<uint32_t>(reinterpret_cast<uintptr_t>(owner));
  GuestMemory view(GuestMemory::Mode::DirectView);
  view.observe_mapping(0x10000,page,GuestPermission::Read); // stale synthetic metadata must disappear
  view.refresh_direct_view_from_proc_maps();
  check(view.accessible(pc,4,GuestPermission::Write));
  view.write<uint32_t>(pc,0x12345678); check(*static_cast<uint32_t*>(owner)==0x12345678);
  // Each notification changes metadata without changing the actual host maps.
  // A following identical procfs snapshot must repair every notification.
  view.refresh_direct_view_from_proc_maps();
  view.observe_protection(pc,page,GuestPermission::Read);
  check(!view.accessible(pc,4,GuestPermission::Write));
  view.refresh_direct_view_from_proc_maps(); check(view.accessible(pc,4,GuestPermission::Write));
  view.observe_unmapping(pc,page); check(!view.accessible(pc,4,GuestPermission::Read));
  view.refresh_direct_view_from_proc_maps(); check(view.accessible(pc,4,GuestPermission::Write));
  view.observe_mapping(0x10000,page,GuestPermission::Read);
  view.refresh_direct_view_from_proc_maps(); check(!view.accessible(0x10000,4,GuestPermission::Read));
  view.clear_observed_mappings(); check(!view.accessible(pc,4,GuestPermission::Read));
  view.refresh_direct_view_from_proc_maps(); check(view.accessible(pc,4,GuestPermission::Write));
  // A real open failure must fail closed, then rebuild from an unchanged maps
  // file after the limit is restored, even if an earlier snapshot was cached.
  struct rlimit old_limit; check(getrlimit(RLIMIT_NOFILE,&old_limit)==0);
  struct rlimit no_files=old_limit; no_files.rlim_cur=0;
  check(setrlimit(RLIMIT_NOFILE,&no_files)==0);
  bool failed=false;
  try { view.refresh_direct_view_from_proc_maps(); }
  catch(const std::runtime_error&) { failed=true; }
  check(setrlimit(RLIMIT_NOFILE,&old_limit)==0);
  check(failed && !view.accessible(pc,4,GuestPermission::Read));
  view.refresh_direct_view_from_proc_maps(); check(view.accessible(pc,4,GuestPermission::Write));
  for(unsigned i=0;i<4;++i) view.refresh_direct_view_from_proc_maps();
  const auto stable_start=std::chrono::steady_clock::now();
  for(unsigned i=0;i<2000;++i) view.refresh_direct_view_from_proc_maps();
  const auto stable_us=std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now()-stable_start).count();
  // Different objects share only the temporary read buffer, never parsed rights
  // or invalidation state. A second view's notification must be repaired too.
  GuestMemory another(GuestMemory::Mode::DirectView);
  another.refresh_direct_view_from_proc_maps();
  another.observe_protection(pc,page,GuestPermission::Read);
  view.refresh_direct_view_from_proc_maps(); check(view.accessible(pc,4,GuestPermission::Write));
  check(!another.accessible(pc,4,GuestPermission::Write));
  another.refresh_direct_view_from_proc_maps(); check(another.accessible(pc,4,GuestPermission::Write));
  // Splitting and merging a VMA must defeat the unchanged-snapshot fast path.
  check(mprotect(static_cast<char*>(owner)+page,page,PROT_READ)==0);
  view.refresh_direct_view_from_proc_maps();
  check(view.accessible(pc,4,GuestPermission::Write));
  check(!view.accessible(pc+page,4,GuestPermission::Write));
  check(view.accessible(pc+page*2,4,GuestPermission::Write));
  check(mprotect(owner,page*3,PROT_READ|PROT_WRITE)==0);
  view.refresh_direct_view_from_proc_maps(); check(view.accessible(pc+page,4,GuestPermission::Write));
  check(mprotect(owner,page,PROT_READ)==0);
  view.refresh_direct_view_from_proc_maps();
  check(view.accessible(pc,4,GuestPermission::Read)); check(!view.accessible(pc,4,GuestPermission::Write));
  view.clear_observed_mappings(); check(!view.accessible(pc,4,GuestPermission::Read));
  check(*static_cast<uint32_t*>(owner)==0x12345678);
  check(munmap(owner,page*3)==0);
  view.refresh_direct_view_from_proc_maps(); check(!view.accessible(pc,4,GuestPermission::Read));
  std::atomic<bool> stop=false;
  std::thread churn([&] {
   while(!stop.load(std::memory_order_relaxed)) {
    void *p=mmap(nullptr,page*3,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(p==MAP_FAILED) continue;
    mprotect(static_cast<char*>(p)+page,page,PROT_READ);
    munmap(p,page*3);
   }
  });
  const auto start=std::chrono::steady_clock::now();
  try { for(unsigned i=0;i<200;++i) view.refresh_direct_view_from_proc_maps(); }
  catch(...) { stop=true;churn.join();throw; }
  stop=true;churn.join();
  const auto us=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
  view.refresh_direct_view_from_proc_maps();
  bool rejected=false;try { GuestMemory owned;owned.refresh_direct_view_from_proc_maps(); }catch(const std::logic_error&) { rejected=true; }
  check(rejected);
  std::cout<<"Host mapping snapshots: notifications/open failure/split/merge/rights/unmap/owner lifetime/concurrent churn passed; 2000 stable refreshes "<<stable_us<<"us; 200 changing refreshes "<<us<<"us\n";
 } catch(const std::exception &e) { std::cerr<<e.what()<<'\n';return 1; }
}
