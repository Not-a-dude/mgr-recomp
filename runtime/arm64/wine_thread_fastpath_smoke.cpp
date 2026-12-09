#include "wine_thread_fastpath.h"
#include "guest_memory.h"
#include "remill/Arch/X86/Runtime/State.h"
#include <cstring>
#include <iostream>
#include <stdexcept>
using namespace mgr::arm64;
namespace {
void check(bool yes,const char *message) { if(!yes) throw std::runtime_error(message); }
}
int main() {
  GuestMemory m;
  const auto rw=GuestPermission::Read|GuestPermission::Write;
  for(auto base:{0x10000u,0x20000u,0x30000u,0x40000u,0x50000u,0x60000u,0x15fd000u,0x18e9000u,0x70000000u}) m.map_zeroed(base,0x10000,rw);
  constexpr uint32_t stack=0x10000,teb=0x20000,expansion=0x30000,fls=0x40000,chunk0=0x50000,chunk7=0x60000;
  constexpr uint32_t get_error=0x71001000,set_error=0x71002000,tls_get=0x71003000,fls_get=0x70003000;
  m.write<uint32_t>(0x15fd1e8,get_error);m.write<uint32_t>(0x15fd10c,set_error);m.write<uint32_t>(0x15fd030,tls_get);
  m.write<uint32_t>(0x18e91c8,5);m.write<uint32_t>(teb+0xe10+5*4,fls_get);
  // PE32 fixture has a direct, named FlsGetValue export at 0x70003000.
  m.write<uint16_t>(0x70000000,0x5a4d);m.write<uint32_t>(0x7000003c,0x80);
  m.write<uint32_t>(0x70000080,0x4550);m.write<uint16_t>(0x70000084,0x14c);m.write<uint16_t>(0x70000098,0x10b);
  m.write<uint32_t>(0x700000d0,0x10000);m.write<uint32_t>(0x700000f8,0x1000);m.write<uint32_t>(0x700000fc,0x100);
  m.write<uint32_t>(0x70001014,1);m.write<uint32_t>(0x70001018,1);m.write<uint32_t>(0x7000101c,0x1100);
  m.write<uint32_t>(0x70001020,0x1200);m.write<uint32_t>(0x70001024,0x1300);
  m.write<uint32_t>(0x70001100,0x3000);m.write<uint32_t>(0x70001200,0x1400);m.write<uint16_t>(0x70001300,0);
  std::memcpy(m.translate(0x70001400,12,GuestPermission::Write),"FlsGetValue",12);
  State s{};
  auto invoke=[&](uint32_t pc,uint32_t arg,unsigned pop) {
    s.gpr.rsp.dword=stack;s.gpr.rip.dword=pc;s.gpr.rbx.dword=0x12345678;s.gpr.rbp.dword=0xabcdef;
    m.write<uint32_t>(stack,0x401234);m.write<uint32_t>(stack+4,arg);
    check(try_win32_thread_fastpath(s,m,pc,teb),"known fastpath declined");
    check(s.gpr.rsp.dword==stack+pop&&s.gpr.rip.dword==0x401234,"stdcall return frame");
    check(s.gpr.rbx.dword==0x12345678&&s.gpr.rbp.dword==0xabcdef,"callee-save registers changed");
    return s.gpr.rax.dword;
  };
  m.write<uint32_t>(teb+0x34,0xdeadbeef);
  check(invoke(get_error,0,4)==0xdeadbeef&&m.read<uint32_t>(teb+0x34)==0xdeadbeef,"GetLastError");
  invoke(set_error,0xfeedbeef,8);check(m.read<uint32_t>(teb+0x34)==0xfeedbeef,"SetLastError");
  for(unsigned i:{0u,63u}) {m.write<uint32_t>(teb+0xe10+4*i,0x80000000+i);check(invoke(tls_get,i,8)==0x80000000+i&&m.read<uint32_t>(teb+0x34)==0,"inline TLS");}
  check(invoke(tls_get,64,8)==0&&m.read<uint32_t>(teb+0x34)==0,"unallocated TLS expansion");
  m.write<uint32_t>(teb+0xf94,expansion);
  for(unsigned i:{64u,1087u}) {m.write<uint32_t>(expansion+4*(i-64),0x90000000+i);check(invoke(tls_get,i,8)==0x90000000+i&&m.read<uint32_t>(teb+0x34)==0,"expanded TLS");}
  for(unsigned i:{1088u,0xffffffffu}) check(invoke(tls_get,i,8)==0&&m.read<uint32_t>(teb+0x34)==87,"invalid TLS index");
  check(invoke(fls_get,1,8)==0&&m.read<uint32_t>(teb+0x34)==87,"unallocated FLS data");
  m.write<uint32_t>(teb+0xfb4,fls);
  for(unsigned i:{0u,0xff0u,0xffffffffu}) check(invoke(fls_get,i,8)==0&&m.read<uint32_t>(teb+0x34)==87,"invalid FLS index");
  check(invoke(fls_get,16,8)==0&&m.read<uint32_t>(teb+0x34)==0,"unallocated FLS chunk");
  m.write<uint32_t>(fls+8,chunk0);m.write<uint32_t>(fls+8+7*4,chunk7);
  m.write<uint32_t>(chunk0+8,0x1234);check(invoke(fls_get,1,8)==0x1234,"FLS first chunk indexing");
  for(unsigned chunk=0,base=0;chunk<8;base+=0x10u<<chunk,++chunk) {
    const uint32_t data=0x50000+chunk*0x1000;
    m.write<uint32_t>(fls+8+chunk*4,data);
    const unsigned first=base?base:1,last=base+(0x10u<<chunk)-1;
    for(unsigned index:{first,last}) {
      m.write<uint32_t>(data+4*(index-base+1),0xa0000000+index);
      check(invoke(fls_get,index,8)==0xa0000000+index&&m.read<uint32_t>(teb+0x34)==0,"FLS chunk boundary");
    }
  }
  auto unchanged=[&](uint32_t pc,uint32_t teb_address) {
    State before;std::memcpy(&before,&s,sizeof(s));const auto error=m.read<uint32_t>(teb+0x34);
    check(!try_win32_thread_fastpath(s,m,pc,teb_address),"unsafe/unknown call handled");
    check(std::memcmp(&s,&before,sizeof(s))==0&&m.read<uint32_t>(teb+0x34)==error,"declined call mutated state");
  };
  unchanged(0x12345678,teb);unchanged(get_error,0);unchanged(get_error,0xfffffff0);
  s.gpr.rsp.dword=0xfffffffc;unchanged(tls_get,teb);
  s.gpr.rsp.dword=stack;m.write<uint32_t>(stack+4,64);m.write<uint32_t>(teb+0xf94,0xff000000);unchanged(tls_get,teb);
  m.write<uint32_t>(0x70001100,0x1050);unchanged(fls_get,teb); // Forwarder, not function.
  m.write<uint32_t>(0x70001100,0x3000);m.write<uint16_t>(0x70001300,4);unchanged(fls_get,teb);
  std::cout<<"Real TEB32 error/TLS/FLS ABI, eight chunks, stdcall and safe fallback passed\n";
}
