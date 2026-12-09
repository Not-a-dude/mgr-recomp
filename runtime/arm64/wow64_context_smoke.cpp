#include "wow64_context.h"
#include "remill/Arch/X86/Runtime/State.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace mgr::arm64;
namespace {
void check(bool v,const char *message) { if(!v) throw std::runtime_error(message); }
uint32_t random_value() { static uint32_t x=0xa172d123; x^=x<<13; x^=x>>17; x^=x<<5; return x; }
template <typename T> void put(uint8_t *p,T v) { std::memcpy(p,&v,sizeof(v)); }
}
int main() {
  for(unsigned iteration=0;iteration<1024;++iteration) {
    State state{};
    Wow64Context context{};
    auto *raw=reinterpret_cast<uint8_t *>(&context);
    for(size_t i=0;i<sizeof(context);++i) raw[i]=uint8_t(random_value());
    context.ContextFlags=kWow64I386|0x2f;
    context.SegCs&=0xffff; context.SegSs&=0xffff; context.SegDs&=0xffff;
    context.SegEs&=0xffff; context.SegFs&=0xffff; context.SegGs&=0xffff;
    auto expected=context;
    load_wow64_context(state,context,0x7ef12000);
    check(state.addr.fs_base.dword==0x7ef12000&&state.seg_caches.fs.base.dword==0x7ef12000,"FS base must use TEB32");
    // Emulate arithmetic changing split flags while leaving rflag stale.
    state.aflag.cf=!state.aflag.cf; state.aflag.pf=!state.aflag.pf;
    state.aflag.af=!state.aflag.af; state.aflag.zf=!state.aflag.zf;
    state.aflag.sf=!state.aflag.sf; state.aflag.df=!state.aflag.df; state.aflag.of=!state.aflag.of;
    expected.EFlags^=0xcd5;
    store_wow64_context(state,context);
    check(context.Eax==expected.Eax&&context.Ebx==expected.Ebx&&context.Ecx==expected.Ecx&&context.Edx==expected.Edx&&context.Esi==expected.Esi&&context.Edi==expected.Edi,"integer roundtrip");
    check(context.Ebp==expected.Ebp&&context.Esp==expected.Esp&&context.Eip==expected.Eip&&context.EFlags==expected.EFlags,"control/split EFLAGS roundtrip");
    check(context.SegCs==expected.SegCs&&context.SegSs==expected.SegSs&&context.SegDs==expected.SegDs&&context.SegEs==expected.SegEs&&context.SegFs==expected.SegFs&&context.SegGs==expected.SegGs,"segment roundtrip");
    check(std::memcmp(context.ExtendedRegisters,expected.ExtendedRegisters,512)==0,"FXSAVE exact80/SSE/reserved-byte roundtrip");
    check(context.Dr0==expected.Dr0&&context.Dr7==expected.Dr7,"unselected debug fields changed");
  }
  State state{};
  Wow64Context legacy{};
  legacy.ContextFlags=kWow64FloatingPoint;
  legacy.FloatSave.ControlWord=0x27f;
  legacy.FloatSave.StatusWord=(5<<11)|0xc77f;
  legacy.FloatSave.ErrorOffset=0x12345678;
  legacy.FloatSave.ErrorSelector=0x03210023;
  legacy.FloatSave.DataOffset=0x56781234;
  legacy.FloatSave.DataSelector=0x2b;
  legacy.FloatSave.Cr0NpxState=0xdeadbeef;
  // Logical ST0..7: valid, zero, infinity, denormal, unsupported, NaN, valid, empty.
  const std::array<uint64_t,8> sig={0x923456789abcdef0ULL,0,0x8000000000000000ULL,1,0x1234,0xc000123456789abcULL,0xffffffffffffffffULL,0xfeedbeef};
  const std::array<uint16_t,8> exp={0x4000,0x8000,0x7fff,0,0x4000,0xffff,1,0};
  const std::array<unsigned,8> tag={0,1,2,2,2,2,0,3};
  for(unsigned i=0;i<8;++i) {
    put(legacy.FloatSave.RegisterArea+10*i,sig[i]); put(legacy.FloatSave.RegisterArea+10*i+8,exp[i]);
    legacy.FloatSave.TagWord|=tag[i]<<(2*((i+5)&7));
  }
  const auto original=legacy;
  load_wow64_context(state,legacy,0x70000000);
  check(state.x87.fxsave.swd.top==5,"nonzero TOP lost");
  for(unsigned i=0;i<8;++i) check(std::memcmp(&state.st.elems[i].val,legacy.FloatSave.RegisterArea+10*i,10)==0,"logical x87 stack rotated incorrectly");
  store_wow64_context(state,legacy);
  check(std::memcmp(&legacy,&original,sizeof(legacy))==0,"legacy x87 tags/status/exact80 roundtrip");
  // Separate status bytes are authoritative after translated x87 operations.
  state.sw.c3=0; state.sw.ie=0;
  store_wow64_context(state,legacy);
  check(legacy.FloatSave.StatusWord==(original.FloatSave.StatusWord&~0x4001u),"stale FSW image used");

  Wow64Context extended{};
  extended.ContextFlags=kWow64FloatingPoint|kWow64ExtendedRegisters;
  extended.FloatSave.ControlWord=0xffff; // Conflicting legacy state must lose.
  put<uint16_t>(extended.ExtendedRegisters,0x37f);
  put<uint16_t>(extended.ExtendedRegisters+2,3<<11);
  extended.ExtendedRegisters[4]=0xa9; // Physical, not logical FTW.
  put<uint32_t>(extended.ExtendedRegisters+24,0x5f81);
  for(unsigned i=0;i<8;++i) {
    put(extended.ExtendedRegisters+32+16*i,sig[i]);
    put(extended.ExtendedRegisters+40+16*i,exp[i]);
    for(unsigned j=0;j<16;++j) extended.ExtendedRegisters[160+16*i+j]=uint8_t(17*i+j);
  }
  load_wow64_context(state,extended,0);
  check(state.x87.fxsave.cwd.flat==0x37f&&state.x87.fxsave.swd.top==3&&state.x87.fxsave.ftw.flat==0xa9,"FXSAVE import precedence/TOP/physical tags");
  check(state.x87.fxsave.mxcsr.flat==0x5f81,"MXCSR import");
  for(unsigned i=0;i<8;++i) {
    check(std::memcmp(&state.st.elems[i].val,extended.ExtendedRegisters+32+16*i,10)==0,"FXSAVE stack logical order");
    const auto *lane=reinterpret_cast<const uint8_t *>(&state.vec[i].xmm);
    for(unsigned j=0;j<16;++j) check(lane[j]==uint8_t(17*i+j),"XMM lane import");
  }
  auto *lane=reinterpret_cast<uint8_t *>(&state.vec[7].xmm);
  lane[15]=0x42; state.x87.fxsave.mxcsr.flat=0x3f80;
  store_wow64_context(state,extended);
  check(extended.ExtendedRegisters[160+7*16+15]==0x42,"XMM lane export");
  check(std::memcmp(extended.ExtendedRegisters+24,"\x80\x3f\0\0",4)==0,"MXCSR export");

  Wow64Context partial; std::memset(&partial,0xa5,sizeof(partial));
  partial.ContextFlags=kWow64Integer;
  const auto before=partial;
  state.gpr.rax.dword=0x11223344;
  store_wow64_context(state,partial);
  check(partial.Eax==0x11223344,"partial integer export");
  check(std::memcmp(&partial.FloatSave,&before.FloatSave,sizeof(partial.FloatSave))==0&&partial.Eip==before.Eip&&std::memcmp(partial.ExtendedRegisters,before.ExtendedRegisters,512)==0,"unselected context fields changed");
  State untouched{};
  untouched.gpr.rip.dword=0x1234; untouched.addr.fs_base.dword=0x5678; untouched.x87.fxsave.cwd.flat=0x37f;
  load_wow64_context(untouched,partial,0x7ef00000);
  check(untouched.gpr.rip.dword==0x1234&&untouched.addr.fs_base.dword==0x5678&&untouched.x87.fxsave.cwd.flat==0x37f,"partial import changed unselected state");
  Wow64Context denied{}; denied.ContextFlags=kWow64I386|0x10;
  bool rejected=false; try { load_wow64_context(untouched,denied,0); } catch(const std::invalid_argument &) { rejected=true; }
  check(rejected&&untouched.gpr.rip.dword==0x1234,"debug context not rejected before mutation");
  std::puts("WOW64 716-byte ABI, randomized split flags/GPR, partial contexts, TOP/tags/exact80 and SSE passed");
}
