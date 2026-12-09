// Included inside NativeGameRenderer::Impl. All packet rewrites precede command
// recording. No guest Texture::gpu mutation or global resource-ID assumptions.
  ShaderConstants shadow_constants(const FrameOp &op,bool vertex) {
    ShaderConstants c{};
    const auto &usage=vertex?op.vs->normal_usage:op.ps->normal_usage;
    size_t cursor=vertex?op.vc_offset:op.pc_offset;
    for(const auto &span:usage.spans) {
      if(cursor+span.size>const_arena.size()||size_t(span.offset)+span.size>sizeof(c))
        throw std::logic_error("Invalid queued shadow constants");
      std::memcpy(reinterpret_cast<std::byte*>(&c)+span.offset,const_arena.data()+cursor,span.size);
      cursor+=span.size;
    }
    return c;
  }
  void pack_shadow_constants(FrameOp &op,const ShaderConstants &v,const ShaderConstants &p) {
    auto pack=[&](const ConstantUsage &usage,const ShaderConstants &c,uint32_t &offset,uint32_t &size) {
      offset=uint32_t(const_arena.size());size=usage.total_bytes;
      const_arena.resize(size_t(offset)+size);size_t cursor=offset;
      for(const auto &span:usage.spans){std::memcpy(const_arena.data()+cursor,reinterpret_cast<const std::byte*>(&c)+span.offset,span.size);cursor+=span.size;}
    };
    pack(op.vs->normal_usage,v,op.vc_offset,op.vc_size);
    pack(op.ps->normal_usage,p,op.pc_offset,op.pc_size);
  }
  std::shared_ptr<Surface> shadow_surface_version(const std::shared_ptr<Surface> &source,
                                                 const std::shared_ptr<GpuImage> &image) {
    auto texture=std::make_shared<Texture>();
    // This native-only target view owns no guest shells or low32 CPU memory.
    const auto &t=*source->texture;
    texture->width=t.width;texture->height=t.height;texture->format=t.format;
    texture->levels=t.levels;texture->faces=t.faces;texture->samples=t.samples;
    texture->usage=t.usage;texture->pool=t.pool;texture->kind=t.kind;
    texture->render_target=t.render_target;texture->depth=t.depth;texture->dirty=false;
    texture->gpu=image;
    auto view=std::make_shared<Surface>();view->texture=std::move(texture);
    view->level=source->level;view->face=source->face;return view;
  }
  bool shadow_full_clear(const FrameOp &op,const std::shared_ptr<Surface> &surface) {
    if(op.kind!=FrameOp::ClearKind||!surface||surface->level||surface->face)return false;
    const auto &s=renderer.image(surface->texture->gpu->id).spec;
    return s.mips==1&&s.layers==1&&op.rects.size()==1&&op.rects[0].left==0&&op.rects[0].top==0&&
        op.rects[0].right==int32_t(s.width)&&op.rects[0].bottom==int32_t(s.height);
  }
  bool shadow_op_observes(const FrameOp &op,ResourceId id) {
    if(!id)return false;
    if(op.depth&&op.depth->texture->gpu->id==id)return true;
    for(const auto &s:op.targets)if(s&&s->texture->gpu->id==id)return true;
    for(unsigned n=0;n<op.texture_keep_count;++n)if(op.texture_keep[n]->id==id)return true;
    return (op.copy_source&&op.copy_source->id==id)||(op.copy_destination&&op.copy_destination->id==id);
  }
  void resolve_deferred_shadow_stencil() {
    auto &saved=deferred_shadow_stencil;
    if(!saved.depth)return;
    // A future batch must not observe stale stencil/depth. If its first exact
    // allocation observer fully clears every previously touched aspect, discard
    // the deferred work. Otherwise replay original clear+stencil-only receivers
    // BEFORE this batch can overwrite either saved map generation.
    bool discard=false;
    for(const auto &op:frame)if(shadow_op_observes(op,saved.depth)) {
      discard=op.kind==FrameOp::ClearKind&&op.depth&&
          (op.clear_flags&saved.operations[0].clear_flags)==saved.operations[0].clear_flags&&
          shadow_full_clear(op,op.depth);break;
    }
    if(!discard) {
      for(const auto &owner:saved.resources.images.owners)pin_image(owner);
      for(const auto &owner:saved.resources.buffers.owners)pin_buffer(owner);
      for(unsigned n=0;n<2;++n)pack_shadow_constants(saved.operations[n+1],saved.vertex[n],saved.fragment[n]);
      std::vector<FrameOp> combined;combined.reserve(saved.operations.size()+frame.size());
      for(auto &op:saved.operations)combined.push_back(std::move(op));
      for(auto &op:frame)combined.push_back(std::move(op));
      frame.swap(combined);
      if(profiling||profile_requested)std::fprintf(stderr,"[MGR Vulkan SHADOW STENCIL] frame=%llu replay=1 exact_future_observer=1\n",static_cast<unsigned long long>(frames));
    }
    saved.operations.clear();saved.resources.clear();saved.depth=0;
  }
  void fuse_shadow_receivers() {
    std::vector<size_t> receivers;
    for(size_t n=0;n<frame.size();++n)
      if(frame[n].kind==FrameOp::DrawKind&&frame[n].ps&&frame[n].ps->is_shadow_receiver&&
          !frame[n].shadow_stencil_replay&&!frame[n].fused_shadow)receivers.push_back(n);
    if(receivers.size()!=2)return;
    const size_t ni=receivers[0],fi=receivers[1];const auto &near=frame[ni],&far=frame[fi];
    auto reject=[&](const char *why){if(profiling||profile_requested)
      std::fprintf(stderr,"[MGR Vulkan SHADOW FUSION] frame=%llu eligible=0 reason=%s\n",static_cast<unsigned long long>(frames),why);};
    if(!near.targets[0]||!near.depth||!far.targets[0]||!far.depth||near.vs!=far.vs||near.ps!=far.ps||
        near.vs->normal.fused_shadow_spirv.empty()||near.ps->normal.fused_shadow_spirv.empty())return reject("shader_or_targets");
    const auto &nb=base_pipeline_storage[near.base_pipeline],&fb=base_pipeline_storage[far.base_pipeline];
    const ResourceId map=near.draw.fragment_textures[11].image,mask=near.targets[0]->texture->gpu->id,mask_depth=near.depth->texture->gpu->id;
    if(!map||far.draw.fragment_textures[11].image!=map||far.targets[0]->texture->gpu->id!=mask||far.depth->texture->gpu->id!=mask_depth||
        !near.draw.fragment_textures[6].image||near.draw.fragment_textures[6]!=far.draw.fragment_textures[6]||
        near.draw.fragment_textures[11].sampler!=far.draw.fragment_textures[11].sampler||
        near.shadow_clip_policy!=far.shadow_clip_policy||near.shadow_gather_policy||far.shadow_gather_policy)
      return reject("samplers_or_policy");
    // These are populated only for one-level nearest R32 textures with no
    // anisotropy. Divergent cascade selection must not introduce implicit-LOD
    // changes for an unknown mipmapped/aniso sampling contract.
    if(!near.uniform_samplers[6].image||!near.uniform_samplers[11].image||
        !far.uniform_samplers[6].image||!far.uniform_samplers[11].image)
      return reject("nearest_r32_contract");
    auto receiver_state=[&](const FrameOp &op,const BasePipelineSpec &base,bool second) {
      const auto &p=base.spec;
      const VkStencilOpState expected{VK_STENCIL_OP_KEEP,VK_STENCIL_OP_INCREMENT_AND_WRAP,VK_STENCIL_OP_KEEP,VK_COMPARE_OP_NOT_EQUAL,255,255,1};
      if(base.alpha_test||base.point_sprite||p.depth_test||p.depth_write||!p.stencil_test||p.samples!=VK_SAMPLE_COUNT_1_BIT||p.alpha_to_coverage||
          p.blend.size()!=1||op.draw.stencil_reference!=1||std::memcmp(&p.stencil_front,&expected,sizeof(expected))||
          std::memcmp(&p.stencil_back,&expected,sizeof(expected))||op.srgb_write||op.active_query||op.draw.instances!=1)return false;
      for(unsigned n=1;n<4;++n)if(op.targets[n])return false;
      const auto &b=p.blend[0];
      return second?(b.blendEnable&&b.colorBlendOp==VK_BLEND_OP_MIN&&b.alphaBlendOp==VK_BLEND_OP_MIN&&b.colorWriteMask==12):(!b.blendEnable&&b.colorWriteMask==15);
    };
    if(!receiver_state(near,nb,false)||!receiver_state(far,fb,true))return reject("receiver_state");
    auto equal_vector_bytes=[](const auto &a,const auto &b){return a.size()==b.size()&&
        (a.empty()||!std::memcmp(a.data(),b.data(),a.size()*sizeof(a[0])));};
    if(!equal_vector_bytes(nb.spec.attributes,fb.spec.attributes)||!equal_vector_bytes(nb.spec.bindings,fb.spec.bindings))return reject("vertex_layout");
    if(nb.spec.topology!=fb.spec.topology||nb.spec.cull!=fb.spec.cull||nb.spec.front_face!=fb.spec.front_face||nb.spec.polygon_mode!=fb.spec.polygon_mode||
        near.draw.count!=far.draw.count||near.draw.first!=far.draw.first||near.draw.base_vertex!=far.draw.base_vertex||near.draw.index_buffer!=far.draw.index_buffer||
        near.draw.index_offset!=far.draw.index_offset||near.draw.index_type!=far.draw.index_type||near.draw_stream_count!=far.draw_stream_count||
        std::memcmp(&near.draw.viewport,&far.draw.viewport,sizeof(VkViewport))||std::memcmp(&near.draw.scissor,&far.draw.scissor,sizeof(VkRect2D))||
        near.draw.correction!=far.draw.correction)return reject("geometry");
    for(unsigned n=0;n<near.draw_stream_count;++n)if(near.draw_streams[n].buffer!=far.draw_streams[n].buffer||
        near.draw_streams[n].binding!=far.draw_streams[n].binding||near.draw_streams[n].offset!=far.draw_streams[n].offset)return reject("streams");
    auto image_ok=[&](ResourceId id,VkFormat format,uint32_t w,uint32_t h){const auto &s=renderer.image(id).spec;
      return s.format==format&&s.width==w&&s.height==h&&s.samples==VK_SAMPLE_COUNT_1_BIT&&s.mips==1&&s.layers==1;};
    const auto &mask_spec=renderer.image(mask).spec;
    if(!image_ok(map,VK_FORMAT_R32_SFLOAT,1024,1024)||!image_ok(near.draw.fragment_textures[6].image,VK_FORMAT_R32_SFLOAT,1600,720)||
        !image_ok(mask,mask_spec.format,1600,720)||(mask_spec.format!=VK_FORMAT_B8G8R8A8_UNORM&&mask_spec.format!=VK_FORMAT_R8G8B8A8_UNORM))return reject("image_contract");
    size_t mc=SIZE_MAX,nc=SIZE_MAX,fc=SIZE_MAX;
    for(size_t n=0;n<fi;++n)if(frame[n].kind==FrameOp::ClearKind) {
      auto k=targets_key(frame[n]);if(n<ni&&k.targets[0]==mask)mc=n;
      if(k.targets[0]==map){if(n<ni)nc=n;else fc=n;}
    }
    if(mc==SIZE_MAX||nc==SIZE_MAX||fc==SIZE_MAX||!frame[nc].depth)return reject("clear_chain");
    FusedShadowChain chain{nc,mc,ni,fc,fi,map,frame[nc].depth->texture->gpu->id,mask,mask_depth,true,true,true};
    std::vector<std::vector<ResourceId>> colors(frame.size()),reads(frame.size());std::vector<FusedShadowOpView> views(frame.size());
    for(size_t n=0;n<frame.size();++n) {
      const auto &op=frame[n];auto &v=views[n];auto k=targets_key(op);
      v.kind=op.kind==FrameOp::DrawKind?FusedShadowOpKind::Draw:op.kind==FrameOp::ClearKind?FusedShadowOpKind::Clear:
          op.kind==FrameOp::CopyKind?FusedShadowOpKind::Copy:FusedShadowOpKind::Other;
      for(auto id:k.targets)if(id)colors[n].push_back(id);
      for(unsigned j=0;j<op.texture_keep_count;++j)reads[n].push_back(op.texture_keep[j]->id);
      if(op.copy_source)reads[n].push_back(op.copy_source->id);
      if(op.copy_destination)colors[n].push_back(op.copy_destination->id);
      v.colors=colors[n];v.reads=reads[n];v.depth_stencil=k.depth;v.active_query=op.active_query;
      v.full_color_clear=(op.clear_flags&1)&&shadow_full_clear(op,op.targets[0]);
      v.full_stencil_clear=(op.clear_flags&4)&&shadow_full_clear(op,op.depth);v.stencil_clear=op.stencil;
    }
    if(!eligible_fused_shadow_chain(views,chain))return reject("allocation_observer_chain");
    auto nv=shadow_constants(near,true),fv=shadow_constants(far,true),np=shadow_constants(near,false),fp=shadow_constants(far,false);
    auto clear=argb(frame[mc].color);auto packed=prepare_fused_shadow_constants(nv,fv,np,fp,clear);
    if(!packed)return reject("constant_contract");
    if(!fused_near_image) {
      ImageSpec spec=renderer.image(map).spec;
      auto owner=std::make_shared<GpuImage>();owner->r=&renderer;owner->id=renderer.create_image(spec);fused_near_image=std::move(owner);
    }
    if(fused_original_vs!=near.vs.get()||fused_original_ps!=near.ps.get()) {
      fused_vs_shader=std::make_shared<Shader>(*near.vs);fused_ps_shader=std::make_shared<Shader>(*near.ps);
      auto &v=*fused_vs_shader,&p=*fused_ps_shader;
      v.normal.spirv=v.normal.fused_shadow_spirv;v.normal.ubo_override_spirv.clear();v.vs_overrides.clear();
      v.normal_usage=analyze_shader_constants(v.normal.spirv,0);v.normal.debug_label+="/fused-near-far";
      p.normal.spirv=p.normal.fused_shadow_spirv;p.normal.uniform_texture_spirv.clear();p.normal_uniform_specs.clear();
      p.normal.sampler_mask|=1u<<12;p.normal.sampler_dimensions[12]=1;p.normal.discard=false;
      p.normal_usage=analyze_shader_constants(p.normal.spirv,1);p.normal_shadow_gather_policy=false;p.normal.debug_label+="/fused-near-far";
      fused_original_vs=near.vs.get();fused_original_ps=near.ps.get();fused_pipeline=UINT32_MAX;
    }
    if(fused_pipeline==UINT32_MAX||fused_original_base!=near.base_pipeline) {
      BasePipelineSpec base=nb;base.spec.stencil_test=false;base.spec.blend[0].blendEnable=false;
      base.spec.blend[0].colorWriteMask=15;base.depth_behavior.fragment_discard=false;base.depth_behavior.stencil_write=false;
      fused_pipeline=uint32_t(base_pipeline_storage.size());base_pipeline_storage.push_back(std::move(base));
      fused_original_base=near.base_pipeline;
    }
    // Preserve original DS contents lazily: replay is only needed if a future
    // observer appears before a complete re-clear. Saved operations never write
    // color, and own exact immutable map/buffer versions until resolution.
    auto &saved=deferred_shadow_stencil;
    saved.depth=mask_depth;saved.operations={frame[mc],near,far};saved.vertex={nv,fv};saved.fragment={np,fp};
    saved.operations[0].targets={};saved.operations[0].clear_flags&=6;
    auto depth_version=shadow_surface_version(near.depth,near.depth->texture->gpu);
    for(auto &op:saved.operations)op.depth=depth_version;
    for(unsigned n=0;n<2;++n) {
      auto &replay=saved.operations[n+1];replay.targets={};replay.shadow_stencil_replay=true;
      auto found=shadow_replay_pipeline_bases.find(replay.base_pipeline);
      if(found==shadow_replay_pipeline_bases.end()) {
        const auto original=replay.base_pipeline;
        BasePipelineSpec b=base_pipeline_storage[original];b.spec.blend.clear();
        replay.base_pipeline=uint32_t(base_pipeline_storage.size());base_pipeline_storage.push_back(std::move(b));
        shadow_replay_pipeline_bases.emplace(original,replay.base_pipeline);
      }else replay.base_pipeline=found->second;
      for(unsigned j=0;j<replay.texture_keep_count;++j)for(const auto &owner:frame_resources.images.owners)
        if(owner.get()==replay.texture_keep[j]){saved.resources.images.pin(owner,true);break;}
      for(unsigned j=0;j<replay.buffer_keep_count;++j)for(const auto &owner:frame_resources.buffers.owners)
        if(owner.get()==replay.buffer_keep[j]){saved.resources.buffers.pin(owner,true);break;}
    }
    // Replay NEAR must use the private generation, not subsequently overwritten FAR.
    saved.operations[1].draw.fragment_textures[11].image=fused_near_image->id;
    saved.operations[1].uniform_samplers[11].image=fused_near_image.get();
    saved.resources.images.pin(fused_near_image,true);
    for(unsigned j=0;j<saved.operations[1].texture_keep_count;++j)
      if(saved.operations[1].texture_keep[j]->id==map)saved.operations[1].texture_keep[j]=fused_near_image.get();
    FrameOp fused=near;fused.targets[0]=far.targets[0];fused.depth.reset();fused.vs=fused_vs_shader;fused.ps=fused_ps_shader;
    fused.base_pipeline=fused_pipeline;fused.fused_shadow=true;fused.full_color_overwrite=false;
    fused.draw.fragment_textures[11].image=fused_near_image->id;
    fused.draw.fragment_textures[12]=far.draw.fragment_textures[11];
    fused.texture_keep_count=0;fused.texture_keep[fused.texture_keep_count++]=pin_image(fused_near_image);
    for(unsigned j=0;j<near.texture_keep_count;++j)fused.texture_keep[fused.texture_keep_count++]=near.texture_keep[j];
    pack_shadow_constants(fused,packed->vertex,packed->fragment);
    auto near_surface=shadow_surface_version(frame[nc].targets[0],fused_near_image);
    FrameOp color_clear=frame[mc];color_clear.depth.reset();color_clear.clear_flags=1;
    std::vector<FrameOp> rewritten;rewritten.reserve(frame.size());
    for(size_t n=0;n<frame.size();++n) {
      if(n==mc||n==ni)continue;
      if(n==fi){rewritten.push_back(std::move(color_clear));rewritten.push_back(std::move(fused));continue;}
      if(n>=nc&&n<ni&&n!=mc)frame[n].targets[0]=near_surface;
      rewritten.push_back(std::move(frame[n]));
    }
    frame.swap(rewritten);
    if(profiling||profile_requested)std::fprintf(stderr,"[MGR Vulkan SHADOW FUSION] frame=%llu eligible=1 near_private=%u far_original=%u mask=%u omitted_ds=%u highp=1\n",
        static_cast<unsigned long long>(frames),fused_near_image->id,map,mask,mask_depth);
  }
