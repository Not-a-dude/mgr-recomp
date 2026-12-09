#include "fused_shadow.h"
#include <cassert>
#include <iostream>
#include <limits>
using namespace mgr::vulkan;
struct Constants{std::array<std::array<float,4>,256> c{};};
int main(){
  Constants nv{},fv{},np{},fp{};
  for(unsigned n=0;n<4;++n)np.c[12+n][n]=fp.c[12+n][n]=1;
  np.c[28]={1,2,3,4};fp.c[28]={5,6,7,8};
  auto combined=prepare_fused_shadow_constants(nv,fv,np,fp,{1,0,.5f,1});assert(combined);
  assert(combined->fragment.c[217]==fp.c[13]);
  assert(combined->fragment.c[220]==fp.c[28]);
  assert(combined->fragment.c[234][2]==.5f);
  assert(combined->vertex.c[211]==np.c[28]);
  assert(combined->vertex.c[231]==fp.c[28]);
  fv.c[4][0]=-0.f;assert(!prepare_fused_shadow_constants(nv,fv,np,fp,{1,1,1,1}));fv=nv;
  fp.c[28][0]=std::numeric_limits<float>::infinity();assert(!prepare_fused_shadow_constants(nv,fv,np,fp,{1,1,1,1}));fp=np;
  assert(!prepare_fused_shadow_constants(nv,fv,np,fp,{1,1,-1,1}));
  std::array<uint32_t,1> map{1},mask{2},reads{1},other{7};
  std::array<FusedShadowOpView,10> ops{};
  for(unsigned n:{0u,1u,2u,5u,6u,7u}){ops[n].kind=FusedShadowOpKind::Draw;ops[n].colors=map;ops[n].depth_stencil=3;}
  for(unsigned n:{0u,5u}){ops[n].kind=FusedShadowOpKind::Clear;ops[n].full_color_clear=true;}
  ops[3].kind=FusedShadowOpKind::Clear;ops[3].colors=mask;ops[3].depth_stencil=4;
  ops[3].full_color_clear=ops[3].full_stencil_clear=true;ops[3].stencil_clear=0;
  for(unsigned n:{4u,8u}){ops[n].kind=FusedShadowOpKind::Draw;ops[n].colors=mask;ops[n].reads=reads;ops[n].depth_stencil=4;}
  ops[9].kind=FusedShadowOpKind::Draw;ops[9].colors=other;
  FusedShadowChain chain{0,3,4,5,8,1,3,2,4,true,true,true};
  assert(eligible_fused_shadow_chain(ops,chain));
  auto bad=chain;bad.mask_depth_observer_contract=false;assert(!eligible_fused_shadow_chain(ops,bad));
  bad=chain;bad.receiver_contract=false;assert(!eligible_fused_shadow_chain(ops,bad));
  ops[6].active_query=true;assert(!eligible_fused_shadow_chain(ops,chain));ops[6].active_query=false;
  ops[1].reads=reads;assert(!eligible_fused_shadow_chain(ops,chain));ops[1].reads={};
  ops[9].depth_stencil=4;assert(!eligible_fused_shadow_chain(ops,chain));ops[9].depth_stencil=0;
  ops[3].stencil_clear=1;assert(!eligible_fused_shadow_chain(ops,chain));ops[3].stencil_clear=0;
  ops[7].kind=FusedShadowOpKind::Copy;assert(!eligible_fused_shadow_chain(ops,chain));ops[7].kind=FusedShadowOpKind::Draw;
  ops[5].full_color_clear=false;assert(!eligible_fused_shadow_chain(ops,chain));
  std::cout<<"Fused shadow constants/alias/observer/query/order guards PASS\n";
}
