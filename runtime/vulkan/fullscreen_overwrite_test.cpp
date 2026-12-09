#include "fullscreen_overwrite.h"
#include <cassert>
#include <iostream>
#include <vector>

using namespace mgr::vulkan;
namespace {
uint32_t reg(uint32_t type,uint32_t index,bool destination=false,uint32_t mask=15) {
  return 0x80000000u|((type&7)<<28)|((type&24)<<8)|index|
         ((destination?mask:0xe4u)<<16);
}
void instruction(std::vector<uint32_t> &words,uint32_t op,
                 std::initializer_list<uint32_t> args) {
  words.push_back(op|(uint32_t(args.size())<<24));
  words.insert(words.end(),args);
}
std::vector<uint32_t> declarations() {
  std::vector<uint32_t> words{0xfffe0300u};
  instruction(words,31,{0x80000000u,reg(1,0,true)});
  instruction(words,31,{0x80000005u,reg(1,1,true)});
  instruction(words,31,{0x80000000u,reg(6,0,true)});
  instruction(words,31,{0x80000005u,reg(6,1,true)});
  return words;
}
std::span<const std::byte> bytes(const std::vector<uint32_t> &words) {
  return std::as_bytes(std::span(words));
}
}
int main() {
  std::array<std::array<float,4>,256> constants{};
  FullscreenOverwriteInput input;
  input.width=1600;input.height=720;input.subpixel_precision_bits=8;
  input.viewport={0,720,1600,-720};input.constants=constants;
  input.positions={{{-1,-1,.5,1},{1,-1,.5,1},{-1,1,.5,1},{1,1,.5,1}}};
  const auto ordinary_positions=input.positions;
  auto mov=declarations();
  instruction(mov,1,{reg(6,0,true),reg(1,0)});
  // Unrelated UV arithmetic and relative addressing are outside POSITION's
  // backward slice. No invented UV values may influence the coverage decision.
  instruction(mov,2,{reg(6,1,true),reg(1,1),reg(2,200)});
  instruction(mov,1,{reg(6,1,true),reg(2,40)|0x2000u,reg(3,0)});
  mov.push_back(65535);input.vertex_shader=bytes(mov);
  constants[200][0]=std::numeric_limits<float>::quiet_NaN();
  auto proof=prove_fullscreen_strip(input);
  assert(proof.covers&&proof.position_instructions==1);
  input.viewport={0,0,1600,720};assert(prove_fullscreen_strip(input).covers);
  input.viewport={0,720,1600,-720};
  input.correction={1.f/1600,-1.f/720,1,0};
  assert(!prove_fullscreen_strip(input).covers); // First centers are on uncertain edges.
  for(auto &p:input.positions) {p[0]*=1.01f;p[1]*=1.01f;}
  assert(prove_fullscreen_strip(input).covers); // Actual geometric guard band.
  input.positions=ordinary_positions;input.correction={0,0,1,0};
  input.positions[0][0]+=1.5f/1600;input.positions[2][0]+=1.5f/1600;
  assert(!prove_fullscreen_strip(input).covers); // First pixel column is really uncovered.
  input.positions=ordinary_positions;
  input.width=input.height=1;input.viewport={0,1,1,-1};
  assert(prove_fullscreen_strip(input).covers);
  input.width=1600;input.height=720;input.viewport={0,720,1600,-720};
  input.positions={{{0,-1.2f,.5,1},{1.2f,0,.5,1},{-1.2f,0,.5,1},{0,1.2f,.5,1}}};
  assert(!prove_fullscreen_strip(input).covers); // Large bounding box, missing corners.
  input.positions=ordinary_positions;
  std::swap(input.positions[1],input.positions[3]);
  assert(!prove_fullscreen_strip(input).covers); // Folded actual strip.
  input.positions=ordinary_positions;
  input.positions[3]=input.positions[2];assert(!prove_fullscreen_strip(input).covers);
  input.positions=ordinary_positions;
  input.positions[0][3]=-1;assert(!prove_fullscreen_strip(input).covers);
  input.positions=ordinary_positions;
  input.positions[0][2]=-0.1f;assert(!prove_fullscreen_strip(input).covers);
  input.positions=ordinary_positions;
  input.positions[0][2]=1.1f;assert(!prove_fullscreen_strip(input).covers);
  input.positions=ordinary_positions;
  input.positions[0][0]=std::numeric_limits<float>::infinity();
  assert(!prove_fullscreen_strip(input).covers);
  input.positions=ordinary_positions;
  input.viewport[2]=800;assert(!prove_fullscreen_strip(input).covers);
  input.viewport[2]=1600;

  for(uint32_t row=0;row<4;++row) {
    constants[8+row][row]=1;constants[16+row][row]=1;constants[24+row][row]=1;
  }
  auto matrices=declarations();
  for(uint32_t row=0;row<4;++row)
    instruction(matrices,9,{reg(0,0,true,1u<<row),reg(1,0),reg(2,16+row)});
  for(uint32_t row=0;row<4;++row)
    instruction(matrices,9,{reg(6,0,true,1u<<row),reg(0,0),reg(2,8+row)});
  matrices.push_back(65535);input.vertex_shader=bytes(matrices);
  proof=prove_fullscreen_strip(input);assert(proof.covers&&proof.position_instructions==8);
  constants[8][0]=.9f;assert(!prove_fullscreen_strip(input).covers);
  constants[8][0]=std::numeric_limits<float>::quiet_NaN();
  assert(!prove_fullscreen_strip(input).covers);constants[8][0]=1;

  auto gather=declarations();
  for(uint32_t row=0;row<4;++row)
    instruction(gather,9,{reg(6,0,true,1u<<row),reg(1,0),reg(2,24+row)});
  gather.push_back(65535);input.vertex_shader=bytes(gather);
  assert(prove_fullscreen_strip(input).covers);
  auto defined_w=declarations();
  instruction(defined_w,81,{reg(2,0,true),0x3f800000u,0,0,0});
  for(uint32_t row=0;row<3;++row)
    instruction(defined_w,9,{reg(6,0,true,1u<<row),reg(1,0),reg(2,24+row)});
  instruction(defined_w,1,{reg(6,0,true,8),reg(2,0)&~0x00ff0000u});
  defined_w.push_back(65535);input.vertex_shader=bytes(defined_w);
  constants[0][0]=std::numeric_limits<float>::quiet_NaN();
  assert(prove_fullscreen_strip(input).covers); // DEF shadows application UBO.
  auto unsupported=declarations();
  instruction(unsupported,2,{reg(6,0,true),reg(1,0),reg(2,24)});
  unsupported.push_back(65535);input.vertex_shader=bytes(unsupported);
  assert(!prove_fullscreen_strip(input).covers);
  unsupported=declarations();
  instruction(unsupported,1,{reg(6,0,true),reg(2,24)|0x2000u,reg(3,0)});
  unsupported.push_back(65535);input.vertex_shader=bytes(unsupported);
  assert(!prove_fullscreen_strip(input).covers);
  unsupported=mov;unsupported.insert(unsupported.end()-1,0x01000028u);
  unsupported.insert(unsupported.end()-1,reg(14,0));input.vertex_shader=bytes(unsupported);
  assert(!prove_fullscreen_strip(input).covers); // Any flow invalidates slicing.
  input.vertex_shader=bytes(mov).first(bytes(mov).size()-4);
  assert(!prove_fullscreen_strip(input).covers);
  auto uninitialized=declarations();
  instruction(uninitialized,1,{reg(6,0,true),reg(0,0)});
  uninitialized.push_back(65535);input.vertex_shader=bytes(uninitialized);
  assert(!prove_fullscreen_strip(input).covers);

  // A real binary32 sequential dot, reassociation and fused contraction all
  // lie inside the evaluator's error enclosure, including cancellation/FTZ.
  using namespace mgr::vulkan::fullscreen_detail;
  for(auto values : {std::array<float,4>{1e15f,1.f,-1e15f,.25f},
                     std::array<float,4>{1e-20f,1e-20f,-1e-20f,1.f},
                     std::array<float,4>{1.f/3,1.f/7,-1.f/5,1.f/11}}) {
    std::array<Interval,4> a{},b{};std::array<float,4> products{};
    float sequential=0,fused=0;
    for(size_t c=0;c<4;++c) {
      const float factor=c==1?-.7f:.9f;
      a[c]={values[c],values[c]};b[c]={factor,factor};
      products[c]=values[c]*factor;sequential+=products[c];
      fused=std::fma(values[c],factor,fused);
    }
    Interval bound;assert(dot(a,b,bound));
    const float tree=(products[0]+products[2])+(products[1]+products[3]);
    for(float value:{sequential,fused,tree})assert(bound.lo<=value&&value<=bound.hi);
  }
  std::array<Interval,4> tiny{},scale{};
  for(size_t c=0;c<4;++c) {
    tiny[c]={std::numeric_limits<float>::min(),std::numeric_limits<float>::min()};
    scale[c]={.1f,.1f};
  }
  Interval flushed;assert(dot(tiny,scale,flushed));
  assert(flushed.lo<=0&&flushed.hi>=0); // All four subnormal products may flush.
  std::cout<<"Fullscreen overwrite geometry: MOV/one/two DP4+DEF, ignored UV slice, "
              "convex strip coverage, precision/corner/flow/relative/clip guards: PASS\n";
}
