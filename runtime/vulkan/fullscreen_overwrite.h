#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace mgr::vulkan {

// This proves geometry only. The caller must independently require an opaque,
// undiscarded, full-write-mask, single-sample draw with no depth/stencil/culling,
// a full viewport/scissor, no user clip planes and triangle-strip order 0,1,2,3.
struct FullscreenOverwriteInput {
  std::span<const std::byte> vertex_shader;
  uint32_t position_input = 0;
  std::array<std::array<float, 4>, 4> positions{};
  std::span<const std::array<float, 4>> constants;
  std::array<float, 4> correction{0, 0, 1, 0};
  // Vulkan x,y,width,height; a negative height is supported.
  std::array<float, 4> viewport{};
  uint32_t width = 0, height = 0, subpixel_precision_bits = 0;
};
struct FullscreenOverwriteProof {
  bool covers = false;
  const char *reason = "unsupported";
  uint32_t position_instructions = 0;
};

namespace fullscreen_detail {
struct Interval { double lo = 0, hi = 0; };
inline double down(double x) {
  return std::nextafter(x, -std::numeric_limits<double>::infinity());
}
inline double up(double x) {
  return std::nextafter(x, std::numeric_limits<double>::infinity());
}
inline Interval add(Interval a, Interval b) {
  return {down(a.lo+b.lo), up(a.hi+b.hi)};
}
inline Interval neg(Interval a) { return {-a.hi,-a.lo}; }
inline Interval mul(Interval a, Interval b) {
  const std::array<double,4> p{a.lo*b.lo,a.lo*b.hi,a.hi*b.lo,a.hi*b.hi};
  return {down(*std::min_element(p.begin(),p.end())),
          up(*std::max_element(p.begin(),p.end()))};
}
inline double magnitude(Interval a) {
  return std::max(std::abs(a.lo),std::abs(a.hi));
}
inline bool finite_normal_or_zero(float x) {
  return std::isfinite(x) && (x==0 || std::isnormal(x));
}
inline bool dot(const std::array<Interval,4> &a,
                const std::array<Interval,4> &b, Interval &out) {
  // gamma(7) with FP32 unit roundoff is < 8*FLT_EPSILON. The larger
  // 16*epsilon bound includes all add trees and fused/non-fused contractions.
  // 32*FLT_MIN also encloses intermediate denormal flushing. Inputs must be
  // finite normal-or-zero; the magnitude cap excludes intermediate overflow.
  double mag=0;
  out={0,0};
  bool all_zero=true;
  for(size_t k=0;k<4;++k) {
    if ((a[k].lo==0&&a[k].hi==0)||(b[k].lo==0&&b[k].hi==0)) continue;
    all_zero=false;
    auto product=mul(a[k],b[k]);
    mag=up(mag+magnitude(product));out=add(out,product);
  }
  if(all_zero) {out={0,0};return true;}
  if(!std::isfinite(mag)||mag>std::numeric_limits<float>::max()/32.) return false;
  const double error=up(16.*std::numeric_limits<float>::epsilon()*mag+
                              32.*std::numeric_limits<float>::min());
  out={down(out.lo-error),up(out.hi+error)};
  return true;
}
inline Interval divide_positive(Interval a, Interval b) {
  const std::array<double,4> p{a.lo/b.lo,a.lo/b.hi,a.hi/b.lo,a.hi/b.hi};
  return {down(*std::min_element(p.begin(),p.end())),
          up(*std::max_element(p.begin(),p.end()))};
}
struct Point {Interval x,y;};
inline Interval edge(const Point &a,const Point &b,const Point &p) {
  return add(mul(add(b.x,neg(a.x)),add(p.y,neg(a.y))),
             neg(mul(add(b.y,neg(a.y)),add(p.x,neg(a.x)))));
}
inline uint32_t type(uint32_t t) {return ((t>>28)&7)|((t>>8)&24);}
inline int bank(uint32_t t) {
  const auto n=t&2047;
  switch(type(t)) {
    case 0:return n<32?int(n):-1;
    case 1:return n<16?32+int(n):-1;
    case 6:return n<12?48+int(n):-1;
    default:return -1;
  }
}
inline bool arithmetic(uint32_t op) {
  switch(op) {
    case 1:case 2:case 3:case 4:case 5:case 6:case 7:case 8:case 9:
    case 10:case 11:case 12:case 13:case 14:case 15:case 16:case 17:
    case 18:case 19:case 20:case 21:case 22:case 23:case 24:case 32:
    case 33:case 34:case 35:case 36:case 37:case 46:case 65:case 66:
    case 88:case 90:case 91:case 92:case 93:case 94:case 95:return true;
    default:return false;
  }
}
struct Instruction {
  uint32_t opcode=0,destination=0,source0=0,source1=0;
  uint8_t needed=0;
  bool encoding_ok=false;
};
} // namespace fullscreen_detail

inline FullscreenOverwriteProof
prove_fullscreen_strip(const FullscreenOverwriteInput &in) {
  using namespace fullscreen_detail;
  auto fail=[](const char *why) {return FullscreenOverwriteProof{false,why,0};};
  if(!in.width||!in.height||in.width>(1u<<24)||in.height>(1u<<24)||
     in.constants.size()!=256||in.position_input>=16||
     !in.subpixel_precision_bits||in.subpixel_precision_bits>24)
    return fail("invalid proof inputs");
  if(in.viewport[0]!=0 || in.viewport[2]!=float(in.width) ||
     !((in.viewport[1]==0&&in.viewport[3]==float(in.height))||
       (in.viewport[1]==float(in.height)&&in.viewport[3]==-float(in.height))))
    return fail("viewport is not the complete framebuffer");
  for(auto x:in.correction) if(!finite_normal_or_zero(x)) return fail("nonfinite/subnormal correction");
  if(in.vertex_shader.size()<8||in.vertex_shader.size()%4||in.vertex_shader.size()>65536)
    return fail("invalid shader extent");
  auto word=[&](size_t at) {
    uint32_t w;std::memcpy(&w,in.vertex_shader.data()+at*4,4);return w;
  };
  if(word(0)!=0xfffe0300) return fail("not VS3");
  std::array<Instruction,512> instructions{};
  std::array<std::array<float,4>,256> definitions{};
  std::array<bool,256> defined{};
  size_t count=0,pos=1;
  int position_output=-1;
  bool position_declared=false,ended=false;
  while(pos<in.vertex_shader.size()/4) {
    const auto token=word(pos++),op=token&65535;
    if(op==65535) {ended=pos==in.vertex_shader.size()/4;break;}
    const size_t n=op==65534?((token>>16)&32767):((token>>24)&15);
    if(n>in.vertex_shader.size()/4-pos) return fail("truncated shader");
    if(op==65534) {pos+=n;continue;}
    if(token&0x50000000u) return fail("predication/coissue");
    if(op==31) {
      if(n!=2||(word(pos+1)&0x80002000u)!=0x80000000u)
        return fail("unsupported declaration");
      const auto semantic=word(pos),dst=word(pos+1);
      if((semantic&0xf000fu)==0) {
        if(type(dst)==6) {
          if(position_output!=-1||bank(dst)<0) return fail("ambiguous position output");
          position_output=bank(dst);
        } else if(type(dst)==1&&(dst&2047)==in.position_input) position_declared=true;
      }
    } else if(op==81) {
      if(n!=5||type(word(pos))!=2||(word(pos)&0x0fff2000u)!=0x000f0000u||
         (word(pos)&2047)>=256) return fail("unsupported DEF");
      const auto index=word(pos)&2047;
      for(size_t k=0;k<4;++k) definitions[index][k]=std::bit_cast<float>(word(pos+1+k));
      defined[index]=true;
    } else if(op==47||op==48) {
      if(n!=(op==47?2u:5u)) return fail("invalid literal definition");
    } else if(op==0) {
      if(n) return fail("invalid NOP");
    } else {
      // Every accepted nondeclaration is known to have a destination. Flow,
      // calls, labels, predicates and unknown opcodes fail before slicing.
      if(!arithmetic(op)||!n||count==instructions.size()) return fail("flow/unknown/oversized program");
      const auto dst=word(pos);
      if(!(dst&0x80000000u)) return fail("invalid destination");
      auto &instruction=instructions[count++];
      instruction.opcode=op;instruction.destination=dst;
      if(op==1||op==9) {
        instruction.encoding_ok=n==(op==1?2u:3u)&&!(token&0x00ff0000u);
        if(n>=2) instruction.source0=word(pos+1);
        if(n>=3) instruction.source1=word(pos+2);
      }
    }
    pos+=n;
  }
  if(!ended||position_output<0||!position_declared) return fail("missing canonical END/POSITION");
  std::array<uint8_t,60> live{};live[position_output]=15;
  uint32_t sliced=0;
  for(size_t at=count;at--;) {
    auto &ins=instructions[at];const int dst=bank(ins.destination);
    if(dst<0) continue;
    const auto mask=(ins.destination>>16)&15;
    ins.needed=uint8_t(mask&live[dst]);
    if(!ins.needed) continue;
    if(!ins.encoding_ok||(ins.opcode!=1&&ins.opcode!=9)||(ins.destination&0x0ff02000u))
      return fail("unsupported position producer");
    live[dst]&=uint8_t(~mask);++sliced;
    for(auto source : {ins.source0,ins.opcode==9?ins.source1:ins.source0}) {
      if((source&0x80002000u)!=0x80000000u||((source>>24)&15)>1)
        return fail("relative/modified position source");
      const auto kind=type(source),index=source&2047;
      if(kind==2) {if(index>=256)return fail("constant outside ABI");continue;}
      const int source_bank=bank(source);
      if(source_bank<0) return fail("unsupported position source");
      for(uint32_t c=0;c<4;++c)
        if(ins.opcode==9||(ins.needed&(1u<<c)))
          live[source_bank]|=uint8_t(1u<<((source>>(16+2*c))&3));
    }
  }
  for(size_t b=0;b<live.size();++b)
    if(live[b]&&b!=32+in.position_input) return fail("position depends on unknown input/register");

  std::array<Point,4> screen;
  for(size_t vertex=0;vertex<4;++vertex) {
    std::array<std::array<Interval,4>,60> registers{};
    for(size_t c=0;c<4;++c) {
      const float x=in.positions[vertex][c];
      if(!finite_normal_or_zero(x)) return fail("nonfinite/subnormal position");
      registers[32+in.position_input][c]={x,x};
    }
    auto source=[&](uint32_t token,uint32_t c,Interval &value) {
      const uint32_t component=(token>>(16+2*c))&3,index=token&2047;
      if(type(token)==2) {
        const float x=defined[index]?definitions[index][component]:in.constants[index][component];
        if(!finite_normal_or_zero(x)) return false;
        value={x,x};
      } else value=registers[bank(token)][component];
      if((token>>24)&1) value=neg(value);
      return true;
    };
    for(size_t at=0;at<count;++at) {
      const auto &ins=instructions[at];if(!ins.needed)continue;
      std::array<Interval,4> a{},b{};
      for(uint32_t c=0;c<4;++c)
        if(ins.opcode==9||(ins.needed&(1u<<c))) {
          if(!source(ins.source0,c,a[c])||(ins.opcode==9&&!source(ins.source1,c,b[c])))
            return fail("nonfinite/subnormal constant");
        }
      Interval product;
      if(ins.opcode==9&&!dot(a,b,product))return fail("position overflow risk");
      for(uint32_t c=0;c<4;++c) if(ins.needed&(1u<<c))
        registers[bank(ins.destination)][c]=ins.opcode==1?a[c]:product;
    }
    auto clip=registers[position_output];
    const auto original=clip;
    for(uint32_t c=0;c<3;++c) {
      std::array<Interval,4> a{},b{};
      a[0]=original[c];a[1]=original[3];
      const float scale=c==2?in.correction[2]:1.f;
      const float offset=c==2?in.correction[3]:in.correction[c];
      b[0]={scale,scale};b[1]={offset,offset};
      if(!dot(a,b,clip[c]))return fail("correction overflow risk");
    }
    if(!(clip[3].lo>0)||clip[2].lo<0||clip[2].hi>clip[3].lo)
      return fail("uncertain w/depth clipping");
    for(uint32_t c=0;c<2;++c) {
      auto ndc=divide_positive(clip[c],clip[3]);
      const double origin=in.viewport[c],extent=in.viewport[c+2];
      auto window=add({origin,origin},mul(add(ndc,{1,1}),{extent/2,extent/2}));
      // Enclose binary32 perspective/viewport rounding and a whole raster
      // subpixel quantum, rather than assuming a favorable snapping direction.
      const auto error=up(32.*std::numeric_limits<float>::epsilon()*
                          std::max({1.,magnitude(window),std::abs(extent)})+
                          std::ldexp(1.,-int(in.subpixel_precision_bits)));
      window={down(window.lo-error),up(window.hi+error)};
      if(c==0)screen[vertex].x=window;else screen[vertex].y=window;
    }
  }
  // A convex perimeter in strip order proves the union of both real triangles;
  // a bounding box alone would incorrectly accept folded/diamond/sliver quads.
  const std::array<size_t,4> perimeter{0,1,3,2};
  int orientation=0;
  for(size_t k=0;k<4;++k) {
    const auto turn=edge(screen[perimeter[k]],screen[perimeter[(k+1)%4]],
                         screen[perimeter[(k+2)%4]]);
    const int sign=turn.lo>0?1:turn.hi<0?-1:0;
    if(!sign||(orientation&&orientation!=sign))return fail("nonconvex/uncertain strip");
    orientation=sign;
  }
  for(double x:{.5,in.width-.5})for(double y:{.5,in.height-.5})
    for(size_t k=0;k<4;++k) {
      const auto side=edge(screen[perimeter[k]],screen[perimeter[(k+1)%4]],{{x,x},{y,y}});
      if((orientation>0&&!(side.lo>0))||(orientation<0&&!(side.hi<0)))
        return fail("pixel-center rectangle lacks strict coverage margin");
    }
  return {true,"convex strip covers every pixel center with precision margin",sliced};
}
} // namespace mgr::vulkan
