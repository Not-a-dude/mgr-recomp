#include "wow64_context.h"
#include "remill/Arch/X86/Runtime/State.h"

#include <cstring>
#include <stdexcept>

namespace mgr::arm64 {
namespace {
bool selected(uint32_t flags, uint32_t group) { return (flags & group) == group; }
void validate(uint32_t flags) {
  if ((flags & 0x00ff0000) != kWow64I386 || (flags & 0xffff) & ~0x2fu)
    throw std::invalid_argument("Unsupported WOW64 context architecture, debug registers or XSTATE");
}
template <typename T> T read(const uint8_t *p) { T v; std::memcpy(&v,p,sizeof(v)); return v; }
template <typename T> void write(uint8_t *p,T v) { std::memcpy(p,&v,sizeof(v)); }
constexpr uint32_t arithmetic_mask = 0x8d5u | 0x400u;
void load_flags(State &s,uint32_t f) {
  s.rflag.flat=f;
  s.aflag.cf=(f>>0)&1; s.aflag.pf=(f>>2)&1; s.aflag.af=(f>>4)&1;
  s.aflag.zf=(f>>6)&1; s.aflag.sf=(f>>7)&1; s.aflag.df=(f>>10)&1; s.aflag.of=(f>>11)&1;
}
uint16_t status(const State &s) {
  // Remill keeps TOP/ES/B in the image, but arithmetic conditions and exception
  // sticky flags in separate bytes used by X87.cpp and software extended80.
  uint16_t w=s.x87.fxsave.swd.flat & uint16_t(~0x477fu);
  w|=uint16_t(bool(s.sw.ie))<<0; w|=uint16_t(bool(s.sw.de))<<1;
  w|=uint16_t(bool(s.sw.ze))<<2; w|=uint16_t(bool(s.sw.oe))<<3;
  w|=uint16_t(bool(s.sw.ue))<<4; w|=uint16_t(bool(s.sw.pe))<<5;
  w|=uint16_t(bool(s.sw.sf))<<6;
  w|=uint16_t(bool(s.sw.c0))<<8; w|=uint16_t(bool(s.sw.c1))<<9;
  w|=uint16_t(bool(s.sw.c2))<<10; w|=uint16_t(bool(s.sw.c3))<<14;
  return w;
}
void load_status(State &s,uint16_t w) {
  s.x87.fxsave.swd.flat=w;
  s.sw.ie=(w>>0)&1; s.sw.de=(w>>1)&1; s.sw.ze=(w>>2)&1;
  s.sw.oe=(w>>3)&1; s.sw.ue=(w>>4)&1; s.sw.pe=(w>>5)&1; s.sw.sf=(w>>6)&1;
  s.sw.c0=(w>>8)&1; s.sw.c1=(w>>9)&1; s.sw.c2=(w>>10)&1; s.sw.c3=(w>>14)&1;
}
unsigned classify(const uint8_t *value) {
  const auto significand=read<uint64_t>(value);
  const auto exponent=read<uint16_t>(value+8)&0x7fff;
  if (!exponent && !significand) return 1;  // Signed zero.
  if (!exponent || exponent==0x7fff || !(significand>>63)) return 2;
  return 0;
}
uint16_t full_tags(const State &s) {
  uint16_t tags=0;
  const unsigned top=s.x87.fxsave.swd.top;
  for(unsigned physical=0;physical<8;++physical) {
    const unsigned logical=(physical+8-top)&7;
    const unsigned tag=(s.x87.fxsave.ftw.flat&(1u<<physical)) ?
        classify(reinterpret_cast<const uint8_t *>(&s.st.elems[logical].val)) : 3;
    tags|=tag<<(physical*2);
  }
  return tags;
}
void load_float(State &s,const Wow64FloatingSaveArea &f) {
  auto &x=s.x87.fxsave;
  x.cwd.flat=uint16_t(f.ControlWord); load_status(s,uint16_t(f.StatusWord));
  x.fop=uint16_t(f.ErrorSelector>>16); x.ip=f.ErrorOffset; x.cs.flat=uint16_t(f.ErrorSelector);
  x.dp=f.DataOffset; x.ds.flat=uint16_t(f.DataSelector);
  x.ftw.flat=0;
  for(unsigned i=0;i<8;++i) {
    if (((f.TagWord>>(2*i))&3)!=3) x.ftw.flat|=1u<<i;
    std::memcpy(&s.st.elems[i].val,f.RegisterArea+10*i,10);
    const unsigned physical=(i+x.swd.top)&7;
    std::memcpy(&s.mmx.elems[physical].val,f.RegisterArea+10*i,8);
  }
}
void store_float(const State &s,Wow64FloatingSaveArea &f) {
  const auto &x=s.x87.fxsave;
  f.ControlWord=x.cwd.flat; f.StatusWord=status(s); f.TagWord=full_tags(s);
  f.ErrorOffset=x.ip; f.ErrorSelector=x.cs.flat|(uint32_t(x.fop)<<16);
  f.DataOffset=x.dp; f.DataSelector=x.ds.flat;
  for(unsigned i=0;i<8;++i) std::memcpy(f.RegisterArea+10*i,&s.st.elems[i].val,10);
  // Cr0NpxState is OS bookkeeping, not represented in Remill State.
}
void load_extended(State &s,const uint8_t *e) {
  auto &x=s.x87.fxsave;
  x.cwd.flat=read<uint16_t>(e); load_status(s,read<uint16_t>(e+2));
  x.ftw.flat=e[4]; x.fop=read<uint16_t>(e+6);
  x.ip=read<uint32_t>(e+8); x.cs.flat=read<uint16_t>(e+12);
  x.dp=read<uint32_t>(e+16); x.ds.flat=read<uint16_t>(e+20);
  x.mxcsr.flat=read<uint32_t>(e+24); x.mxcsr_mask.flat=read<uint32_t>(e+28);
  for(unsigned i=0;i<8;++i) {
    std::memcpy(&s.st.elems[i].val,e+32+16*i,10);
    // MMX aliases the physical x87 data bits; State keeps an explicit copy.
    const unsigned physical=(i+x.swd.top)&7;
    std::memcpy(&s.mmx.elems[physical].val,e+32+16*i,8);
    std::memcpy(&s.vec[i].xmm,e+160+16*i,16);
  }
}
void store_extended(const State &s,uint8_t *e) {
  const auto &x=s.x87.fxsave;
  write(e,x.cwd.flat); write(e+2,status(s)); e[4]=x.ftw.flat;
  write(e+6,x.fop); write(e+8,x.ip); write(e+12,x.cs.flat);
  write(e+16,x.dp); write(e+20,x.ds.flat);
  write(e+24,x.mxcsr.flat); write(e+28,x.mxcsr_mask.flat);
  for(unsigned i=0;i<8;++i) {
    std::memcpy(e+32+16*i,&s.st.elems[i].val,10);
    std::memcpy(e+160+16*i,&s.vec[i].xmm,16);
  }
}
}  // namespace

uint32_t compose_wow64_eflags(const State &s) {
  uint32_t f=uint32_t(s.rflag.flat)&~arithmetic_mask;
  f|=uint32_t(bool(s.aflag.cf))<<0; f|=uint32_t(bool(s.aflag.pf))<<2;
  f|=uint32_t(bool(s.aflag.af))<<4; f|=uint32_t(bool(s.aflag.zf))<<6;
  f|=uint32_t(bool(s.aflag.sf))<<7; f|=uint32_t(bool(s.aflag.df))<<10;
  f|=uint32_t(bool(s.aflag.of))<<11;
  return f;
}
void load_wow64_context(State &s,const Wow64Context &c,uint32_t teb32) {
  validate(c.ContextFlags);
  if(selected(c.ContextFlags,kWow64Integer)) {
    s.gpr.rax.dword=c.Eax; s.gpr.rbx.dword=c.Ebx; s.gpr.rcx.dword=c.Ecx;
    s.gpr.rdx.dword=c.Edx; s.gpr.rsi.dword=c.Esi; s.gpr.rdi.dword=c.Edi;
  }
  if(selected(c.ContextFlags,kWow64Control)) {
    s.gpr.rbp.dword=c.Ebp; s.gpr.rsp.dword=c.Esp; s.gpr.rip.dword=c.Eip;
    s.seg.cs.flat=uint16_t(c.SegCs); s.seg.ss.flat=uint16_t(c.SegSs);
    s.addr.cs_base.dword=s.addr.ss_base.dword=0;
    s.seg_caches.cs.base.qword=s.seg_caches.ss.base.qword=0;
    load_flags(s,c.EFlags);
  }
  if(selected(c.ContextFlags,kWow64Segments)) {
    s.seg.ds.flat=uint16_t(c.SegDs); s.seg.es.flat=uint16_t(c.SegEs);
    s.seg.fs.flat=uint16_t(c.SegFs); s.seg.gs.flat=uint16_t(c.SegGs);
    s.addr.ds_base.dword=s.addr.es_base.dword=s.addr.gs_base.dword=0;
    s.seg_caches.ds.base.qword=s.seg_caches.es.base.qword=s.seg_caches.gs.base.qword=0;
    s.addr.fs_base.dword=teb32; s.seg_caches.fs.base.qword=teb32;
  }
  if(selected(c.ContextFlags,kWow64ExtendedRegisters)) load_extended(s,c.ExtendedRegisters);
  else if(selected(c.ContextFlags,kWow64FloatingPoint)) load_float(s,c.FloatSave);
}
void store_wow64_context(const State &s,Wow64Context &c) {
  validate(c.ContextFlags);
  if(selected(c.ContextFlags,kWow64Integer)) {
    c.Eax=s.gpr.rax.dword; c.Ebx=s.gpr.rbx.dword; c.Ecx=s.gpr.rcx.dword;
    c.Edx=s.gpr.rdx.dword; c.Esi=s.gpr.rsi.dword; c.Edi=s.gpr.rdi.dword;
  }
  if(selected(c.ContextFlags,kWow64Control)) {
    c.Ebp=s.gpr.rbp.dword; c.Esp=s.gpr.rsp.dword; c.Eip=s.gpr.rip.dword;
    c.SegCs=s.seg.cs.flat; c.SegSs=s.seg.ss.flat; c.EFlags=compose_wow64_eflags(s);
  }
  if(selected(c.ContextFlags,kWow64Segments)) {
    c.SegDs=s.seg.ds.flat; c.SegEs=s.seg.es.flat; c.SegFs=s.seg.fs.flat; c.SegGs=s.seg.gs.flat;
  }
  if(selected(c.ContextFlags,kWow64FloatingPoint)) store_float(s,c.FloatSave);
  if(selected(c.ContextFlags,kWow64ExtendedRegisters)) store_extended(s,c.ExtendedRegisters);
}
}  // namespace mgr::arm64
