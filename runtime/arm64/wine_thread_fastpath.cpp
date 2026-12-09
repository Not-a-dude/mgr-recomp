#include "wine_thread_fastpath.h"
#include "guest_memory.h"
#include "remill/Arch/X86/Runtime/State.h"
#include <array>
#include <cstring>
#include <limits>

namespace mgr::arm64 {
namespace {
constexpr uint32_t get_error_iat=0x015fd1e8, set_error_iat=0x015fd10c, tls_get_iat=0x015fd030;
constexpr uint32_t crt_getter_tls_index=0x018e91c8;
constexpr uint32_t last_error_offset=0x34,tls_offset=0xe10,tls_expansion_offset=0xf94,fls_offset=0xfb4;
bool readable(const GuestMemory &m,uint64_t p,size_t length) {
  return p<=UINT32_MAX && m.accessible(uint32_t(p),length,GuestPermission::Read);
}
bool writable(const GuestMemory &m,uint64_t p,size_t length) {
  return p<=UINT32_MAX && m.accessible(uint32_t(p),length,GuestPermission::Write);
}
bool get32(const GuestMemory &m,uint64_t p,uint32_t &value) {
  if(!readable(m,p,4)) return false;
  value=m.read<uint32_t>(uint32_t(p)); return true;
}
bool tls_value(const GuestMemory &m,uint32_t teb,uint32_t index,uint32_t &value) {
  if(index<64) return get32(m,uint64_t(teb)+tls_offset+4*index,value);
  if(index>=1088) { value=0; return true; }
  uint32_t slots;
  if(!get32(m,uint64_t(teb)+tls_expansion_offset,slots)) return false;
  if(!slots) { value=0; return true; }
  return get32(m,uint64_t(slots)+4*(index-64),value);
}
bool equals(const GuestMemory &m,uint64_t p,const char *name,size_t length) {
  return readable(m,p,length)&&std::memcmp(m.translate(uint32_t(p),length),name,length)==0;
}
// Inspect the actual mapped PE export; never assume fixed DLL relocation PCs.
// Wine maps image bases at allocation granularity (64KiB). Forwarded exports
// are excluded; only the function body matching the observed cached PC counts.
bool exported_fls(const GuestMemory &m,uint32_t pc) {
  uint32_t candidate=pc&~0xffffu;
  for(unsigned page=0;page<512 && candidate>=0x10000;++page,candidate-=0x10000) {
    if(!readable(m,candidate,64)||m.read<uint16_t>(candidate)!=0x5a4d) continue;
    uint32_t offset=m.read<uint32_t>(candidate+0x3c);
    const uint64_t nt=uint64_t(candidate)+offset;
    if(offset>0x100000 || !readable(m,nt,144) || m.read<uint32_t>(uint32_t(nt))!=0x4550 ||
       m.read<uint16_t>(uint32_t(nt+4))!=0x14c || m.read<uint16_t>(uint32_t(nt+24))!=0x10b) continue;
    const uint32_t image_size=m.read<uint32_t>(uint32_t(nt+80));
    if(!image_size || uint64_t(candidate)+image_size>uint64_t(UINT32_MAX)+1 ||
       pc<candidate || uint64_t(pc)>=uint64_t(candidate)+image_size) continue;
    const auto inside=[&](uint64_t p,uint64_t length) {
      return p>=candidate && p<uint64_t(candidate)+image_size && length<=uint64_t(candidate)+image_size-p;
    };
    const uint32_t exports=m.read<uint32_t>(uint32_t(nt+120));
    const uint32_t export_size=m.read<uint32_t>(uint32_t(nt+124));
    const uint64_t table=uint64_t(candidate)+exports;
    if(!exports || export_size<40 || !inside(table,export_size) || !readable(m,table,40)) return false;
    const uint32_t functions=m.read<uint32_t>(uint32_t(table+20));
    const uint32_t count=m.read<uint32_t>(uint32_t(table+24));
    const uint64_t function_table=uint64_t(candidate)+m.read<uint32_t>(uint32_t(table+28));
    const uint64_t names=uint64_t(candidate)+m.read<uint32_t>(uint32_t(table+32));
    const uint64_t ordinals=uint64_t(candidate)+m.read<uint32_t>(uint32_t(table+36));
    if(count>65536 || functions>65536 || !inside(names,uint64_t(count)*4) ||
       !inside(ordinals,uint64_t(count)*2) || !inside(function_table,uint64_t(functions)*4) ||
       !readable(m,names,uint64_t(count)*4) ||
       !readable(m,ordinals,uint64_t(count)*2) || !readable(m,function_table,uint64_t(functions)*4)) return false;
    for(uint32_t i=0;i<count;++i) {
      const uint64_t name=uint64_t(candidate)+m.read<uint32_t>(uint32_t(names+i*4));
      if(!inside(name,12) || !equals(m,name,"FlsGetValue",12)) continue;
      const auto ordinal=m.read<uint16_t>(uint32_t(ordinals+i*2));
      if(ordinal>=functions) return false;
      const auto rva=m.read<uint32_t>(uint32_t(function_table+ordinal*4));
      return rva<image_size && !(rva>=exports && uint64_t(rva)<uint64_t(exports)+export_size) && uint64_t(candidate)+rva==pc;
    }
    return false;
  }
  return false;
}
}

bool try_win32_thread_fastpath(State &s,GuestMemory &m,uint32_t pc,uint32_t teb) noexcept {
 try {
  enum Kind { Unknown,GetError,SetError,TlsGet,FlsGet } kind=Unknown;
  uint32_t address;
  if(pc && get32(m,get_error_iat,address) && pc==address) kind=GetError;
  else if(pc && get32(m,set_error_iat,address) && pc==address) kind=SetError;
  else if(pc && get32(m,tls_get_iat,address) && pc==address) kind=TlsGet;
  else {
    uint32_t index,cached;
    if(pc && get32(m,crt_getter_tls_index,index) && index<1088 &&
       tls_value(m,teb,index,cached) && cached==pc && exported_fls(m,pc)) kind=FlsGet;
  }
  if(kind==Unknown || !teb) return false;
  const uint32_t esp=s.gpr.rsp.dword;
  const unsigned pop=kind==GetError ? 4 : 8;
  if(uint64_t(esp)+pop>UINT32_MAX || !readable(m,esp,pop)) return false;
  const uint64_t error_address=uint64_t(teb)+last_error_offset;
  if(!readable(m,error_address,4) || (kind!=GetError && !writable(m,error_address,4))) return false;
  uint32_t value=s.gpr.rax.dword,error=0;
  const uint32_t argument=kind==GetError ? 0 : m.read<uint32_t>(esp+4);
  if(kind==GetError) value=m.read<uint32_t>(uint32_t(error_address));
  else if(kind==SetError) error=argument;
  else if(kind==TlsGet) {
    if(!tls_value(m,teb,argument,value)) return false;
    if(argument>=1088) error=87;
  } else {
    uint32_t fls;
    if(!argument || argument>=0xff0) { value=0; error=87; }
    else if(!get32(m,uint64_t(teb)+fls_offset,fls)) return false;
    else if(!fls) { value=0; error=87; }
    else {
      uint32_t chunk=0,index=argument;
      while(index>=(0x10u<<chunk)) index-=0x10u<<chunk++;
      uint32_t data;
      if(!get32(m,uint64_t(fls)+8+4*chunk,data)) return false;
      if(!data) value=0;
      else if(!get32(m,uint64_t(data)+4*(index+1),value)) return false;
    }
  }
  // Commit only after all accesses were checked. These APIs may clobber flags
  // and volatile registers; retaining them is valid and preserves callee-saves.
  const uint32_t return_pc=m.read<uint32_t>(esp);
  if(kind!=GetError) m.write<uint32_t>(uint32_t(error_address),error);
  s.gpr.rax.dword=value;
  s.gpr.rip.dword=return_pc;
  s.gpr.rsp.dword=esp+pop;
  return true;
 } catch(...) {
   // Never unwind through Remill frames. A stale/incomplete guest mapping
   // snapshot declines the accessor so Wine/FEX retains real fault handling.
   return false;
 }
}
}
