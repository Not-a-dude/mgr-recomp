#pragma once
// Private, content-addressed offline texture replacements. Guest bytes never change.
#include "upload_validation.h"
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <optional>

namespace mgr::vulkan {
inline std::array<unsigned char,32> texture_digest(std::span<const std::byte> bytes) {
  using Sha=unsigned char *(*)(const unsigned char *,size_t,unsigned char *);
  static void *lib=dlopen("libcrypto.so.3",RTLD_NOW|RTLD_LOCAL);
  static auto sha=lib?reinterpret_cast<Sha>(dlsym(lib,"SHA256")):nullptr;
  if(!sha) throw std::runtime_error("Texture SHA256 unavailable");
  std::array<unsigned char,32> result{};
  sha(reinterpret_cast<const unsigned char *>(bytes.data()),bytes.size(),result.data());
  return result;
}
inline std::string texture_hex(const std::array<unsigned char,32> &digest) {
  constexpr char digits[]="0123456789abcdef";std::string out;
  for(auto b:digest) {out+=digits[b>>4];out+=digits[b&15];}return out;
}
inline void texture_u32(std::vector<std::byte> &out,uint32_t v) {
  for(unsigned i=0;i<4;++i)out.push_back(std::byte((v>>(8*i))&255));
}
inline uint32_t texture_u32(std::span<const std::byte> in,size_t at) {
  if(at>in.size() || in.size()-at<4)throw std::runtime_error("Texture header truncated");
  uint32_t v=0;for(unsigned i=0;i<4;++i)v|=uint32_t(in[at+i])<<(i*8);return v;
}
inline bool astc_source_format(uint32_t f) {
  return f==0x31545844 || f==0x33545844 || f==0x35545844;
}
inline std::vector<std::byte> texture_source(uint32_t w,uint32_t h,uint32_t mips,
    uint32_t faces,uint32_t format,std::span<const std::byte> data) {
  std::vector<std::byte> out;
  for(char c:std::string("MGRTEX01"))out.push_back(std::byte(c));
  for(auto v:{w,h,mips,faces,format,uint32_t(data.size())})texture_u32(out,v);
  out.insert(out.end(),data.begin(),data.end());return out;
}
inline VkFormat astc_format(uint32_t x,uint32_t y,bool srgb=false) {
  constexpr std::array<std::array<uint32_t,2>,14> blocks{{{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}}};
  for(size_t i=0;i<blocks.size();++i)if(blocks[i][0]==x && blocks[i][1]==y)
    return VkFormat(uint32_t(VK_FORMAT_ASTC_4x4_UNORM_BLOCK)+2*i+(srgb?1:0));
  throw std::runtime_error("Invalid ASTC footprint");
}
struct CachedAstc {
  VkFormat linear=VK_FORMAT_UNDEFINED,srgb=VK_FORMAT_UNDEFINED;
  std::vector<std::byte> data;
  std::vector<VkBufferImageCopy> regions;
};
inline CachedAstc parse_astc_cache(std::span<const std::byte> file,
    uint32_t w,uint32_t h,uint32_t mips,uint32_t faces,uint32_t format) {
  // Header: magic[8], nine LE uint32, SHA256(payload)[32], then mip/face chain.
  constexpr size_t header=76;
  if(file.size()<header || std::memcmp(file.data(),"MGRASTC1",8))
    throw std::runtime_error("Invalid ASTC cache header");
  if(!w || !h || !mips || mips>15 || (faces!=1 && faces!=6) || !astc_source_format(format))
    throw std::runtime_error("Invalid ASTC source topology");
  const std::array<uint32_t,5> wanted{w,h,mips,faces,format};
  for(size_t i=0;i<wanted.size();++i)if(texture_u32(file,8+i*4)!=wanted[i])
    throw std::runtime_error("ASTC source metadata mismatch");
  uint32_t bx=texture_u32(file,28),by=texture_u32(file,32);
  if(texture_u32(file,36)!=0 || texture_u32(file,40)!=file.size()-header)
    throw std::runtime_error("ASTC profile/length mismatch");
  auto payload=file.subspan(header);auto digest=texture_digest(payload);
  if(std::memcmp(digest.data(),file.data()+44,32))throw std::runtime_error("ASTC payload digest mismatch");
  CachedAstc out;out.linear=astc_format(bx,by);out.srgb=astc_format(bx,by,true);
  size_t offset=0;
  for(uint32_t face=0;face<faces;++face)for(uint32_t mip=0;mip<mips;++mip) {
    uint32_t mw=std::max(1u,w>>mip),mh=std::max(1u,h>>mip);
    uint64_t n=((uint64_t(mw)+bx-1)/bx)*((uint64_t(mh)+by-1)/by)*16;
    if(offset>payload.size() || n>payload.size()-offset)throw std::runtime_error("ASTC chain truncated");
    VkBufferImageCopy r{};r.bufferOffset=offset;
    r.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,mip,face,1};r.imageExtent={mw,mh,1};
    out.regions.push_back(r);offset+=size_t(n);
  }
  if(offset!=payload.size())throw std::runtime_error("ASTC chain trailing bytes");
  out.data.assign(payload.begin(),payload.end());
  ImageSpec spec;spec.width=w;spec.height=h;spec.mips=mips;spec.layers=faces;spec.format=out.linear;
  validate_upload(spec,out.data.size(),out.regions);return out;
}
inline std::optional<CachedAstc> read_astc_cache(const std::filesystem::path &directory,
    const std::string &key,uint32_t w,uint32_t h,uint32_t mips,uint32_t faces,uint32_t fmt) {
  std::ifstream f(directory/(key+".astcpack"),std::ios::binary|std::ios::ate);
  if(!f)return std::nullopt;
  auto size=f.tellg();if(size<76 || size>64*1024*1024)throw std::runtime_error("ASTC cache size");
  std::vector<std::byte> bytes(static_cast<size_t>(size));f.seekg(0);
  if(!f.read(reinterpret_cast<char *>(bytes.data()),bytes.size()))throw std::runtime_error("ASTC cache read");
  return parse_astc_cache(bytes,w,h,mips,faces,fmt);
}
} // namespace mgr::vulkan
