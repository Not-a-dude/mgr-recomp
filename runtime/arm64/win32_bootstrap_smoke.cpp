#include "win32_bootstrap.h"
#include "remill/Arch/X86/Runtime/State.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>
#include <cstdlib>
#include <string>
#include <map>
#include <algorithm>
using namespace mgr::arm64;
int main(int argc, char **argv) {
 assert(argc == 3);
 GuestMemory m;
 auto pe=PeImage::load(argv[1],m);
 m.map_zeroed(0x7fe00000,0x100000,GuestPermission::Read|GuestPermission::Write);
 m.map_zeroed(0x7ffde000,0x1000,GuestPermission::Read|GuestPermission::Write);
 m.map_zeroed(0x20000000,0x1000,GuestPermission::Read|GuestPermission::Write);
 if (std::string(argv[2]) == "invalid") {
   bool rejected = false;
   try { Win32Bootstrap invalid(m,pe); } catch (const std::invalid_argument &) { rejected = true; }
   assert(rejected); return 0;
 }
 Win32Bootstrap w(m,pe);w.set_executable_path("/tmp/Музыка/METAL GEAR RISING REVENGEANCE.exe");w.install_imports();State s{};
 auto thunk=[&](const char*name){for(auto &i:pe.imports()) if(i.name==name)return m.read<uint32_t>(i.iat_address);throw std::runtime_error(name);};
 auto call=[&](uint32_t pc,std::initializer_list<uint32_t> args){s.gpr.rsp.dword=0x7fe10000;s.gpr.rip.dword=pc;m.write<uint32_t>(s.gpr.rsp.dword,0x12345678);unsigned j=0;for(auto a:args)m.write<uint32_t>(s.gpr.rsp.dword+4+4*j++,a);w.invoke(s,pc);assert(s.gpr.rsp.dword==0x7fe10004+4*args.size());assert(s.gpr.rip.dword==0x12345678);return s.gpr.rax.dword;};
 // Read the actual guest environment through its stdcall import thunk.
 auto environment = call(thunk("GetEnvironmentStringsW"), {});
 assert(environment);
 std::map<std::u16string, std::vector<std::u16string>> entries;
 for (uint32_t at=environment; m.read<uint16_t>(at);) {
   std::u16string value;
   while (auto c=m.read<uint16_t>(at)) { value.push_back(c); at+=2; }
   at+=2;
   auto equals=value.find(u'=');
   auto key=value.substr(0,equals);
   for (auto &c:key) if(c>=u'A'&&c<=u'Z') c+=u'a'-u'A';
   entries[key].push_back(value.substr(equals+1));
 }
 assert(entries[u"mgr_test_keep"] == std::vector<std::u16string>{u"Привет \U0001f600"});
 if (std::string(argv[2]) == "override") {
   const char16_t *keys[]={u"userprofile",u"homedrive",u"homepath",u"appdata",u"localappdata"};
   for (auto key:keys) assert(entries[key].size()==1);
   auto profile=entries[u"userprofile"][0];
   assert(profile.find(u"Профиль \U0001f600")!=std::u16string::npos);
   assert(profile.substr(0,3)==u"Z:\\");
   assert(entries[u"homedrive"][0]==u"Z:");
   assert(entries[u"homepath"][0]==profile.substr(2));
   assert(entries[u"appdata"][0]==profile+u"\\AppData\\Roaming");
   assert(entries[u"localappdata"][0]==profile+u"\\AppData\\Local");
 } else {
   assert(entries[u"userprofile"].size()==2);
   assert(entries[u"userprofile"][0]==u"original-one");
   assert(entries[u"userprofile"][1]==u"original-two");
   assert(entries[u"homedrive"][0]==u"Q:");
 }
 assert(call(thunk("FreeEnvironmentStringsW"), {environment}));
 assert(call(thunk("QueryPerformanceCounter"),{0x20000000}));assert(m.read<uint64_t>(0x20000000));
 call(thunk("GetSystemTimeAsFileTime"),{0x20000000});assert(m.read<uint64_t>(0x20000000)>116444736000000000ULL);
 auto heap=call(thunk("HeapCreate"),{0,0x1000,0});assert(heap);
 auto p=call(thunk("HeapAlloc"),{heap,8,31});assert(p);assert(m.read<uint32_t>(p)==0);m.write<uint32_t>(p,0xabcdef01);
 auto q=call(thunk("HeapReAlloc"),{heap,8,p,9000});assert(q&&q!=p);assert(m.read<uint32_t>(q)==0xabcdef01);assert(m.read<uint32_t>(q+5000)==0);
 assert(call(thunk("HeapFree"),{heap,0,q}));assert(!m.accessible(q,1,GuestPermission::Read));
 auto idx=call(thunk("TlsAlloc"),{});assert(call(thunk("TlsSetValue"),{idx,0x55555555}));assert(call(thunk("TlsGetValue"),{idx})==0x55555555);
 auto dynamic=[&](const char*name){std::strcpy(reinterpret_cast<char*>(m.translate(0x20000100,128,GuestPermission::Write)),name);return call(thunk("GetProcAddress"),{0xf0000000,0x20000100});};
 auto v=call(dynamic("VirtualAlloc"),{0,8192,0x3000,4});assert(v==0x40000000);m.write<uint32_t>(v,7);assert(call(dynamic("VirtualProtect"),{v,8192,2,0x20000000}));assert(m.read<uint32_t>(0x20000000)==4);assert(!m.accessible(v,1,GuestPermission::Write));assert(call(dynamic("VirtualFree"),{v,0,0x8000}));
 std::strcpy(reinterpret_cast<char*>(m.translate(0x20000000,32,GuestPermission::Write)),"FlsAlloc");
 auto dyn=call(thunk("GetProcAddress"),{0xf0000000,0x20000000});assert(w.handles(dyn));assert(call(dyn,{0})==0);

 assert(call(thunk("SetHandleCount"),{32})==32);
 const char16_t russian[]=u"Привет";std::memcpy(m.translate(0x20000200,sizeof(russian),GuestPermission::Write),russian,sizeof(russian));
 auto converted=call(thunk("WideCharToMultiByte"),{1251,0,0x20000200,0xffffffff,0x20000300,64,0,0x20000380});assert(converted==7);assert(m.read<uint8_t>(0x20000300)==0xcf);assert(m.read<uint32_t>(0x20000380)==0);
 assert(call(thunk("MultiByteToWideChar"),{1251,0,0x20000300,0xffffffff,0x20000400,64})==7);assert(std::memcmp(m.translate(0x20000400,sizeof(russian)),russian,sizeof(russian))==0);
 const char16_t emoji[]={0xd83d,0xde00,0};std::memcpy(m.translate(0x20000200,sizeof(emoji),GuestPermission::Write),emoji,sizeof(emoji));
 assert(call(thunk("WideCharToMultiByte"),{65001,0,0x20000200,0xffffffff,0,0,0,0})==5);
 assert(call(thunk("WideCharToMultiByte"),{65001,0,0x20000200,0xffffffff,0x20000300,64,0,0})==5);assert(m.read<uint32_t>(0x20000300)==0x80989ff0);
 assert(call(thunk("MultiByteToWideChar"),{65001,8,0x20000300,0xffffffff,0x20000400,64})==3);assert(std::memcmp(m.translate(0x20000400,sizeof(emoji)),emoji,sizeof(emoji))==0);
 assert(call(thunk("GetModuleFileNameA"),{0,0x20000500,256})>3);assert(m.read<uint8_t>(0x20000500)=='Z');

 const char16_t classify[]=u"AaЖж0 !";std::memcpy(m.translate(0x20000200,sizeof(classify),GuestPermission::Write),classify,sizeof(classify));
 assert(call(thunk("GetStringTypeW"),{1,0x20000200,0xffffffff,0x20000300}));
 assert(m.read<uint16_t>(0x20000300)&1);assert(m.read<uint16_t>(0x20000302)&2);assert(m.read<uint16_t>(0x20000304)&1);assert(m.read<uint16_t>(0x20000306)&2);assert(m.read<uint16_t>(0x20000308)&4);assert(m.read<uint16_t>(0x2000030a)&8);assert(m.read<uint16_t>(0x2000030c)&16);
 const char16_t mixed[]=u"aЯßÖz";const char16_t upper[]=u"AЯßÖZ";const char16_t lower[]=u"aяßöz";std::memcpy(m.translate(0x20000200,sizeof(mixed),GuestPermission::Write),mixed,sizeof(mixed));
 assert(call(thunk("LCMapStringW"),{0x419,0x200,0x20000200,0xffffffff,0,0})==6);
 assert(call(thunk("LCMapStringW"),{0x419,0x200,0x20000200,0xffffffff,0x20000300,64})==6);assert(std::memcmp(m.translate(0x20000300,sizeof(upper)),upper,sizeof(upper))==0);
 assert(call(thunk("LCMapStringW"),{0x419,0x100,0x20000200,0xffffffff,0x20000300,64})==6);assert(std::memcmp(m.translate(0x20000300,sizeof(lower)),lower,sizeof(lower))==0);
 assert(!call(thunk("LCMapStringW"),{0x419,0x300,0x20000200,0xffffffff,0x20000300,64}));assert(call(thunk("GetLastError"),{})==1004);
 const char16_t deseret[]={0xd801,0xdc00,0};const char16_t deseret_lower[]={0xd801,0xdc28,0};std::memcpy(m.translate(0x20000200,sizeof(deseret),GuestPermission::Write),deseret,sizeof(deseret));
 assert(call(thunk("LCMapStringW"),{0x419,0x100,0x20000200,0xffffffff,0x20000300,64})==3);assert(std::memcmp(m.translate(0x20000300,sizeof(deseret_lower)),deseret_lower,sizeof(deseret_lower))==0);
 s.gpr.rsp.dword=0x7fe10000;s.gpr.rip.dword=thunk("SteamAPI_Init");bool blocked=false;try{w.invoke(s,s.gpr.rip.dword);}catch(const std::runtime_error&e){blocked=std::strstr(e.what(),"SteamAPI_Init");}assert(blocked&&s.gpr.rsp.dword==0x7fe10000);
 std::puts("Win32 stdcall, guest heap, VirtualAlloc/protection, TLS/FLS and unsupported Steam checks passed");
}
