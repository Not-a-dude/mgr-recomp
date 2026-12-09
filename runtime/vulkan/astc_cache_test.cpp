#include "astc_cache.h"
#include <cassert>
#include <iostream>
using namespace mgr::vulkan;
template<class F> void reject(F f) {bool failed=false;try{f();}catch(const std::exception &){failed=true;}assert(failed);}
int main() {
  // Non-multiple extent, tiny mips, every cube face, and deliberate corruption.
  for(uint32_t faces:{1u,6u}) {
    std::vector<std::byte> data(64*faces,std::byte{23}),file;
    for(char c:std::string("MGRASTC1"))file.push_back(std::byte(c));
    for(auto v:{7u,5u,3u,faces,0x35545844u,6u,6u,0u,uint32_t(data.size())})texture_u32(file,v);
    auto digest=texture_digest(data);for(auto c:digest)file.push_back(std::byte(c));
    file.insert(file.end(),data.begin(),data.end());
    auto cache=parse_astc_cache(file,7,5,3,faces,0x35545844);
    assert(cache.data==data && cache.regions.size()==3*faces);
    assert(cache.regions.back().imageExtent.width==1);
    reject([&]{parse_astc_cache(file,8,5,3,faces,0x35545844);});
    file.back()^=std::byte{1};reject([&]{parse_astc_cache(file,7,5,3,faces,0x35545844);});
    file.back()^=std::byte{1};file.pop_back();reject([&]{parse_astc_cache(file,7,5,3,faces,0x35545844);});
  }
  for(uint32_t x:{4u,5u,6u,8u,10u,12u})assert(upload_block(astc_format(x,x)).width==x);
  reject([]{astc_format(7,7);});
  auto bytes=texture_source(4,4,1,1,0x31545844,std::vector<std::byte>(8));
  assert(bytes.size()==40 && texture_hex(texture_digest(bytes)).size()==64);
  auto source_hash=texture_digest(bytes);bytes.back()=std::byte{1};assert(texture_digest(bytes)!=source_hash);
  std::cout<<"ASTC cache integrity, cube/mip ranges and content identity: PASS\n";
}
