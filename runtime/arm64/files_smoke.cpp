#include "win32_files.h"
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <unistd.h>
#include <sys/stat.h>
using namespace mgr::arm64;
void check(bool yes,const char *what){if(!yes)throw std::runtime_error(what);}
int main(){
 char temporary[]="/tmp/mgr-win32-files-XXXXXX";
 char *made=mkdtemp(temporary); check(made,"mkdtemp");
 std::filesystem::path directory(made);
 try {
  GuestMemory memory;memory.map_zeroed(0x10000,0x10000,GuestPermission::Read|GuestPermission::Write);
  uint32_t error=0;Win32Files files(memory,[&](uint32_t e){error=e;});
  files.set_executable_path((directory/"game.exe").string());
  auto str=[&](uint32_t p,const std::string &s){std::memcpy(memory.translate(p,s.size()+1,GuestPermission::Write),s.c_str(),s.size()+1);return p;};
  auto call=[&](const char *n,std::vector<uint32_t> a){auto r=files.invoke(n,a);check(r.has_value(),"API declined");return *r;};
  str(0x10000,"probe.bin");
  auto f=call("CreateFileA",{0x10000,0xc0000000,3,0,1,0,0});check(f>=0xe0000000&&f!=0xffffffff,"create");
  str(0x13000,"hello");
  check(call("WriteFile",{f,0x13000,5,0x13ff0,0})==1&&memory.read<uint32_t>(0x13ff0)==5,"write");
  check(call("GetFileSize",{f,0x13fe0})==5&&memory.read<uint32_t>(0x13fe0)==0,"size");
  check(call("GetFileInformationByHandle",{f,0x14000})==1&&memory.read<uint32_t>(0x14024)==5,"information");
  check(call("SetFilePointer",{f,0,0,0})==0,"seek");
  check(call("ReadFile",{f,0x13100,5,0x13ff0,0})==1&&std::memcmp(memory.translate(0x13100,5),"hello",5)==0,"read");
  check(call("ReadFile",{f,0x13100,5,0x13ff0,0})==1&&memory.read<uint32_t>(0x13ff0)==0,"EOF");
  check(call("SetFilePointer",{f,0xffffffff,0,0})==0xffffffff&&error==131,"negative seek");
  check(call("SetFilePointer",{f,2,0,0})==2&&call("SetEndOfFile",{f})==1,"truncate");
  check(call("GetFileSize",{f,0})==2&&call("FlushFileBuffers",{f})==1,"flush");
  memory.write<uint32_t>(0x13fe0,1);
  check(call("SetFilePointer",{f,7,0x13fe0,0})==7&&memory.read<uint32_t>(0x13fe0)==1,"64-bit seek");
  check(call("SetEndOfFile",{f})==1,"sparse truncate");
  check(call("GetFileSize",{f,0x13fe0})==7&&memory.read<uint32_t>(0x13fe0)==1,"64-bit size");
  check(call("GetFileInformationByHandle",{f,0x14000})==1&&memory.read<uint32_t>(0x14020)==1&&memory.read<uint32_t>(0x14024)==7,"64-bit information");
  check(call("SetFilePointer",{f,2,0,0})==2&&call("SetEndOfFile",{f})==1,"restore sparse file");
  check(call("GetFileType",{f})==1&&call("CloseHandle",{f})==1,"close");
  str(0x11000,"copy.bin");str(0x12000,"moved.bin");
  check(call("CopyFileA",{0x10000,0x11000,1})==1,"copy");
  check(call("CopyFileA",{0x10000,0x11000,1})==0&&error==80,"copy existence");
  check(call("MoveFileA",{0x11000,0x12000})==1,"move");
  check(::chmod((directory/"moved.bin").c_str(),0444)==0,"readonly fixture");
  check(call("DeleteFileA",{0x12000})==0&&error==5,"readonly deletion");
  check(call("CopyFileA",{0x10000,0x12000,0})==0&&error==5,"readonly copy target");
  check(std::filesystem::file_size(directory/"moved.bin")==2,"readonly contents preserved");
  check(::chmod((directory/"moved.bin").c_str(),0644)==0,"restore fixture mode");
  check(call("GetFileAttributesA",{0x11000})==0xffffffff&&error==2,"missing attributes");
  const auto hold=call("CreateFileA",{0x10000,0x80000000,1,0,3,0,0});
  check(call("CreateFileA",{0x10000,0x40000000,3,0,2,0,0})==0xffffffff&&error==32,"sharing");
  check(call("GetFileSize",{hold,0})==2,"failed open preserved contents");
  check(call("DeleteFileA",{0x10000})==0&&error==32,"delete sharing");
  check(call("CloseHandle",{hold})==1,"close held");
  const char16_t unicode[]=u"тест.bin";
  std::memcpy(memory.translate(0x15000,sizeof(unicode),GuestPermission::Write),unicode,sizeof(unicode));
  const auto wide=call("CreateFileW",{0x15000,0xc0000000,3,0,1,0,0});check(wide!=0xffffffff,"wide create");
  check(call("WriteFile",{wide,0x13000,5,0x13ff0,0})==1&&call("CloseHandle",{wide})==1,"wide write");
  files.setACP(1251);str(0x11000,"\xd2\xe5\xf1\xf2.bin");
  const auto ansi=call("CreateFileA",{0x11000,0x80000000,1,0,3,0,0});check(ansi!=0xffffffff,"CP1251 case-insensitive open");
  check(call("ReadFile",{ansi,0x13100,5,0x13ff0,0})==1&&std::memcmp(memory.translate(0x13100,5),"hello",5)==0,"Unicode contents");
  check(call("CloseHandle",{ansi})==1,"ANSI close");
  str(0x11000,"*.*");auto search=call("FindFirstFileA",{0x11000,0x14000});check(search!=0xffffffff,"find first");
  unsigned matches=0;bool saw_unicode=false;
  do {++matches;std::string n(reinterpret_cast<char *>(memory.translate(0x1402c,260)));saw_unicode|=n=="\xf2\xe5\xf1\xf2.bin";}
  while(call("FindNextFileA",{search,0x14000}));
  check(matches==3&&saw_unicode&&error==18,"enumeration");check(call("FindClose",{search})==1,"find close");
  str(0x11000,"subdir");check(call("CreateDirectoryA",{0x11000,0})==1,"mkdir");
  check(call("SetCurrentDirectoryA",{0x11000})==1,"chdir");str(0x11000,"..");check(call("SetCurrentDirectoryA",{0x11000})==1,"parent cwd");
  str(0x11000,"subdir");check(call("RemoveDirectoryA",{0x11000})==1,"rmdir");
  check(call("DeleteFileA",{0x10000})==1&&call("DeleteFileA",{0x12000})==1,"delete");
  check(!files.invoke("ReadFile",{0x100,0x13100,1,0x13ff0,0}),"stdin fallback");
  check(!files.invoke("GetFileType",{0x101}),"stdout fallback");
  check(!files.invoke("WriteFile",{0x102,0x13100,1,0x13ff0,0}),"stderr fallback");
  check(!files.invoke("CloseHandle",{0xdeadbeef}),"other handle fallback");
  memory.write<uint32_t>(0x13ff0,123);
  check(call("ReadFile",{0xdeadbeef,0x13100,1,0x13ff0,0})==0&&error==6&&memory.read<uint32_t>(0x13ff0)==0,"invalid read cleared byte count");
  bool stopped=false;try{call("CreateFileA",{0x10000,0xc0000000,3,0,1,0x40000000,0});}catch(const std::runtime_error &){stopped=true;}
  check(stopped&&!std::filesystem::exists(directory/"probe.bin"),"unsupported async preserved filesystem");
 }
 catch(...){std::filesystem::remove_all(directory);throw;}
 std::filesystem::remove_all(directory);
 std::cout<<"Win32Files actual IO, UTF16/CP1251 paths, sharing, seek/truncate, 64-bit sparse files, readonly preservation, atomic copy/move and enumeration passed\n";
}
