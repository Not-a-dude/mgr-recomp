#include "game_renderer_impl.h"

namespace mgr::vulkan {
void NativeGameRenderer::Impl::ensure_half_softpt_images(uint32_t w, uint32_t h) {
    if (half_color_id && half_softpt_w == w && half_softpt_h == h)
      return;
    renderer.wait_all();
    half_softpt_w = w;
    half_softpt_h = h;
    half_softpt_pipes.clear();
    ImageSpec cspec{};
    cspec.width = w;
    cspec.height = h;
    cspec.format = VK_FORMAT_B8G8R8A8_UNORM;
    cspec.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT;
    cspec.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    half_color_id = renderer.create_image(cspec);
    ImageSpec dspec{};
    dspec.width = w;
    dspec.height = h;
    dspec.format = VK_FORMAT_D16_UNORM;
    dspec.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    dspec.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    half_depth_id = renderer.create_image(dspec);
    ImageSpec ldspec{};
    ldspec.width = w;
    ldspec.height = h;
    ldspec.format = VK_FORMAT_R16_SFLOAT;
    ldspec.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_SAMPLED_BIT;
    ldspec.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    half_lin_depth_id = renderer.create_image(ldspec);
    if (!half_sampler_id) {
      VkSamplerCreateInfo sinfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sinfo.magFilter = VK_FILTER_LINEAR;
      sinfo.minFilter = VK_FILTER_LINEAR;
      sinfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sinfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sinfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      half_sampler_id = renderer.create_sampler(sinfo);
      sinfo.magFilter = VK_FILTER_NEAREST;
      sinfo.minFilter = VK_FILTER_NEAREST;
      half_depth_sampler_id = renderer.create_sampler(sinfo);
    }
  }
void NativeGameRenderer::Impl::ensure_half_shadow_images() {
    if (half_shadow_color_id && half_shadow_depth_id &&
        half_shadow_map_id && half_shadow_map_ds_id)
      return;
    renderer.wait_all();
    if (!half_sampler_id) {
      VkSamplerCreateInfo sinfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sinfo.magFilter = VK_FILTER_LINEAR;
      sinfo.minFilter = VK_FILTER_LINEAR;
      sinfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sinfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sinfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      half_sampler_id = renderer.create_sampler(sinfo);
      sinfo.magFilter = VK_FILTER_NEAREST;
      sinfo.minFilter = VK_FILTER_NEAREST;
      half_depth_sampler_id = renderer.create_sampler(sinfo);
    }
    auto make_surface = [&](uint32_t w, uint32_t h, VkFormat fmt,
                            VkImageUsageFlags usage, VkImageAspectFlags aspects,
                            VkComponentMapping swizzle, bool is_depth,
                            ResourceId &out_id, std::shared_ptr<Surface> &out_surf) {
      ImageSpec spec{};
      spec.width = w;
      spec.height = h;
      spec.format = fmt;
      spec.usage = usage;
      spec.aspects = aspects;
      spec.sampled_components = swizzle;
      out_id = renderer.create_image(spec);
      auto gpu = std::make_shared<GpuImage>();
      gpu->r = &renderer;
      gpu->id = out_id;
      auto tex = std::make_shared<Texture>();
      tex->width = w;
      tex->height = h;
      tex->render_target = !is_depth;
      tex->depth = is_depth;
      tex->dirty = false;
      tex->gpu = gpu;
      out_surf = std::make_shared<Surface>();
      out_surf->texture = tex;
    };
    const VkComponentMapping r8_swizzle{
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
    const VkComponentMapping id_swizzle{
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    if (!half_shadow_color_id)
      make_surface(400, 180, VK_FORMAT_R8_UNORM,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, r8_swizzle, false,
                   half_shadow_color_id, half_shadow_color_surface);
    if (!half_shadow_depth_id)
      make_surface(400, 180, VK_FORMAT_D24_UNORM_S8_UINT,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                   id_swizzle, true, half_shadow_depth_id, half_shadow_depth_surface);
    if (!half_shadow_map_id)
      make_surface(512, 512, VK_FORMAT_R32_SFLOAT,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, id_swizzle, false,
                   half_shadow_map_id, half_shadow_map_surface);
    if (!half_shadow_map_ds_id)
      make_surface(512, 512, VK_FORMAT_D24_UNORM_S8_UINT,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                   id_swizzle, true, half_shadow_map_ds_id, half_shadow_map_ds_surface);
  }
void NativeGameRenderer::Impl::ensure_half_post_images() {
    if (half_post_copy_id && quarter_post_copy_id)
      return;
    renderer.wait_all();
    auto make_post = [&](uint32_t w, uint32_t h, ResourceId &id,
                         std::shared_ptr<GpuImage> &gpu) {
      ImageSpec spec{};
      spec.width = w;
      spec.height = h;
      spec.format = VK_FORMAT_B8G8R8A8_UNORM;
      spec.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_SAMPLED_BIT;
      spec.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      id = renderer.create_image(spec);
      gpu = std::make_shared<GpuImage>();
      gpu->r = &renderer;
      gpu->id = id;
    };
    make_post(800, 360, half_post_copy_id, half_post_copy_gpu);
    make_post(400, 180, quarter_post_copy_id, quarter_post_copy_gpu);
    make_post(400, 180, quarter_snap_copy_id, quarter_snap_copy_gpu);
    auto init_batch = renderer.begin_batch(1);
    for (ResourceId pid : {half_post_copy_id, quarter_post_copy_id, quarter_snap_copy_id}) {
      init_batch->transition(pid, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    init_batch->submit();
    renderer.wait_all();
  }
ResourceId NativeGameRenderer::Impl::get_half_comp_pipe(VkRenderPass rp, uint32_t subpass) {
    uint64_t key = uint64_t(uintptr_t(rp)) ^ (uint64_t(subpass) * 0x9e3779b97f4a7c15ull);
    if (auto it = half_comp_pipes.find(key); it != half_comp_pipes.end())
      return it->second;
    PipelineSpec cspec{};
    cspec.render_pass = rp;
    cspec.subpass = subpass;
    cspec.vertex = mgr_fs_tri_vert;
    cspec.fragment = mgr_half_comp_frag;
    cspec.cull = VK_CULL_MODE_NONE;
    VkPipelineColorBlendAttachmentState cb{};
    cb.blendEnable = VK_TRUE;
    cb.colorBlendOp = VK_BLEND_OP_ADD;
    cb.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cb.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cb.alphaBlendOp = VK_BLEND_OP_ADD;
    cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cb.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT;
    cspec.blend.push_back(cb);
    ResourceId pipe = renderer.create_pipeline(std::move(cspec));
    half_comp_pipes.emplace(key, pipe);
    return pipe;
  }
std::span<const uint32_t> NativeGameRenderer::Impl::patch_shadow_receiver_r8_spirv(
      std::span<const uint32_t> src) {
    if (src.size() < 5)
      return src;
    if (auto it = half_shadow_spirv_cache.find(src.data());
        it != half_shadow_spirv_cache.end())
      return it->second;
    uint32_t float_id = 0, v4float_id = 0, out_var_id = 0;
    std::set<uint32_t> loc0_ids;
    for (size_t i = 5; i < src.size();) {
      uint32_t wc = src[i] >> 16;
      uint32_t op = src[i] & 0xffffu;
      if (wc == 0 || i + wc > src.size())
        return src;
      if (op == 22 && wc >= 3 && src[i + 2] == 32)
        float_id = src[i + 1];
      else if (op == 23 && wc == 4 && float_id && src[i + 2] == float_id &&
               src[i + 3] == 4)
        v4float_id = src[i + 1];
      else if (op == 71 && wc == 4 && src[i + 2] == 30 && src[i + 3] == 0)
        loc0_ids.insert(src[i + 1]);
      else if (op == 59 && wc >= 4 && src[i + 3] == 3 &&
               loc0_ids.count(src[i + 2]))
        out_var_id = src[i + 2];
      i += wc;
    }
    if (!v4float_id || !out_var_id)
      return src;
    std::vector<uint32_t> dst;
    dst.reserve(src.size() + 36);
    dst.insert(dst.end(), src.begin(), src.begin() + 5);
    bool patched = false;
    for (size_t i = 5; i < src.size();) {
      uint32_t wc = src[i] >> 16;
      uint32_t op = src[i] & 0xffffu;
      if (op == 62 && wc >= 3 && src[i + 1] == out_var_id) {
        uint32_t new_id = dst[3]++;
        uint32_t val_id = src[i + 2];
        dst.push_back((9u << 16) | 79u);
        dst.push_back(v4float_id);
        dst.push_back(new_id);
        dst.push_back(val_id);
        dst.push_back(val_id);
        dst.push_back(2u);
        dst.push_back(2u);
        dst.push_back(2u);
        dst.push_back(2u);
        dst.push_back(src[i]);
        dst.push_back(src[i + 1]);
        dst.push_back(new_id);
        for (size_t k = 3; k < wc; ++k)
          dst.push_back(src[i + k]);
        patched = true;
      } else {
        dst.insert(dst.end(), src.begin() + i, src.begin() + i + wc);
      }
      i += wc;
    }
    if (!patched)
      return src;
    auto [it, _] = half_shadow_spirv_cache.emplace(src.data(), std::move(dst));
    return it->second;
  }
NativeGameRenderer::Impl::Impl(Device &device, GameCallbacks callbacks)
      : d(device), cb(std::move(callbacks)), renderer(d) {
    if (!cb.allocate_low || !cb.make_object || !cb.shader ||
        (!cb.present && !cb.present_mode))
      throw std::invalid_argument("Incomplete native graphics callbacks");
    frame.reserve(1024);
    inflight_frame.reserve(1024);
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext=&subgroup;
    d.vk.GetPhysicalDeviceProperties2(d.physical,&properties);
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    d.vk.GetPhysicalDeviceFeatures2(d.physical,&features);
    shader_query_counts_supported=features.features.fragmentStoresAndAtomics &&
        d.caps.properties.limits.maxStorageBufferRange>=query_counter_banks*sizeof(uint32_t) &&
        d.caps.properties.limits.maxPerStageDescriptorStorageBuffers;
    std::fprintf(stderr,"[MGR Vulkan shader query capability] supported=%u subgroup_stages=%x stores_atomics=%u banks=%u abi=2\n",
        shader_query_counts_supported ? 1u : 0u,subgroup.supportedStages,
        features.features.fragmentStoresAndAtomics,query_counter_banks);
    if (const char *pipe = std::getenv("MGR_NATIVE_PIPELINE");
        pipe && !std::strcmp(pipe, "0"))
      pipeline_frames = false;
    renderer.set_async_resources(pipeline_frames);
    if (const char *fusion = std::getenv("MGR_NATIVE_SNAPSHOT_SUBPASS");
        fusion && !std::strcmp(fusion, "0"))
      fuse_snapshots = false;
    if (const char *tail = std::getenv("MGR_NATIVE_SNAPSHOT_TAIL");
        tail && !std::strcmp(tail, "0"))
      fuse_snapshot_tail = false;
    if (const char *cache = std::getenv("MGR_NATIVE_VERSION_CACHE");
        cache && !std::strcmp(cache, "0"))
      cache_versions = false;
    if (const char *quads = std::getenv("MGR_NATIVE_BATCH_QUADS");
        quads && !std::strcmp(quads, "0"))
      batch_quads = false;
    const_arena.reserve(128 * 1024);
    fast_pipelines.reserve(256);
    base_pipeline_map.reserve(256);
    base_pipeline_storage.reserve(256);
    if (const char *mode = std::getenv("MGR_NATIVE_CLEAR_MODE");
        mode && *mode) {
      if (!std::strcmp(mode, "legacy"))
        clear_mode = ClearMode::Legacy;
      else if (!std::strcmp(mode, "ab"))
        clear_mode = ClearMode::Ab;
      else if (std::strcmp(mode, "merge"))
        throw std::invalid_argument(
            "MGR_NATIVE_CLEAR_MODE must be merge, legacy or ab");
    }
    choose_clear_policy();
    if (const char *path = std::getenv("MGR_NATIVE_FRAME_LOG"); path && *path) {
      frame_log.reset(std::fopen(path, "a"));
      if (!frame_log)
        throw std::runtime_error("Cannot open MGR_NATIVE_FRAME_LOG");
    }
    for (size_t i = 0; i < 256; ++i)
      gamma[i] = gamma[i + 256] = gamma[i + 512] = uint16_t(i * 257);
  }
NativeGameRenderer::Impl::~Impl() {
    // FrameOps/CPU destinations also own raw staging buffers and query pools,
    // whose destruction is not mediated by the renderer's resource tables.
    // Retire while those members are still alive, before member destruction.
    try {
      renderer.wait_all();
    } catch (...) {
      d.vk.DeviceWaitIdle(d.handle);
    }
  }
void NativeGameRenderer::Impl::release_resource(uint32_t kind, uint32_t id) {
    if (kind == MGR_GFX_STATEBLOCK) {
      auto i = state_blocks.find(id);
      if (i != state_blocks.end()) {
        drop_state(i->second);
        state_blocks.erase(i);
      }
    } else if (kind == MGR_GFX_QUERY)
      queries.erase(id);
    else if (kind == MGR_GFX_VERTEXBUFFER || kind == MGR_GFX_INDEXBUFFER)
      buffers.erase(id);
    else if (kind == MGR_GFX_TEXTURE || kind == MGR_GFX_CUBE)
      textures.erase(id);
    else if (kind == MGR_GFX_SURFACE)
      surfaces.erase(id);
    else if (kind == MGR_GFX_VERTEXSHADER || kind == MGR_GFX_PIXELSHADER)
      shaders.erase(id);
    else if (kind == MGR_GFX_DECLARATION)
      declarations.erase(id);
  }
void NativeGameRenderer::Impl::drop(uint32_t shell) {
    if (!shell)
      return;
    auto *object = ptr<MgrGraphicsObject>(shell);
    if (object->refs && --object->refs == 0) {
      release_resource(object->kind, object->id);
      if (cb.free_low)
        cb.free_low(shell);
    }
  }
void NativeGameRenderer::Impl::bind(uint32_t &destination, uint32_t value) {
    if (destination == value)
      return;
    retain(value);
    auto old = destination;
    destination = value;
    drop(old);
  }
void NativeGameRenderer::Impl::retain_state(State &s) {
    for (auto x : s.textures)
      retain(x);
    for (auto x : s.targets)
      retain(x);
    for (auto &x : s.streams)
      retain(x.shell);
    for (auto x : {s.depth, s.vs, s.ps, s.decl, s.index})
      retain(x);
  }
void NativeGameRenderer::Impl::drop_state(State &s) {
    for (auto x : s.textures)
      drop(x);
    for (auto x : s.targets)
      drop(x);
    for (auto &x : s.streams)
      drop(x.shell);
    for (auto x : {s.depth, s.vs, s.ps, s.decl, s.index})
      drop(x);
    s.textures = {};
    s.targets = {};
    for (auto &x : s.streams)
      x.shell = 0;
    s.depth = s.vs = s.ps = s.decl = s.index = 0;
  }
uint32_t NativeGameRenderer::Impl::create_buffer(uint32_t kind, uint32_t length, uint32_t usage,
                         uint32_t fmt, uint32_t pool, uint32_t fvf) {
    if (!length || length > 256 * 1024 * 1024)
      throw std::invalid_argument("Buffer size");
    uint32_t id = next_id++;
    auto b = std::make_shared<CpuBuffer>();
    b->free_low = cb.free_low;
    b->kind = kind;
    b->size = length;
    b->usage = usage;
    b->format = fmt;
    b->pool = pool;
    b->fvf = fvf;
    b->low = cb.allocate_low(length);
    std::memset(ptr<void>(b->low), 0, length);
    b->shell = make(kind, id);
    buffers[id] = b;
    return b->shell;
  }
std::shared_ptr<NativeGameRenderer::Impl::GpuBuffer> NativeGameRenderer::Impl::gpu_buffer(const std::shared_ptr<CpuBuffer> &b) {
    if (b->gpu && b->dirty && b->gpu.use_count() == 1) {
      renderer.write_buffer(b->gpu->id, 0,
                            {ptr<const std::byte>(b->low), b->size});
      b->dirty = false;
      return b->gpu;
    }
    if (cache_versions && b->gpu && b->dirty) {
      for (auto &spare : b->spare_gpu) {
        if (spare.use_count() != 1)
          continue;
        renderer.write_buffer(spare->id, 0,
                              {ptr<const std::byte>(b->low), b->size});
        std::swap(spare, b->gpu);
        b->dirty = false;
        return b->gpu;
      }
    }
    if (!b->gpu || b->dirty) {
      auto g = std::make_shared<GpuBuffer>();
      g->r = &renderer;
      g->id = renderer.create_buffer(b->size,
                                     b->kind == MGR_GFX_INDEXBUFFER
                                         ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                                         : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                     {ptr<const std::byte>(b->low), b->size});
      if (cache_versions && b->gpu)
        b->spare_gpu.push_back(b->gpu);
      b->gpu = g;
      b->dirty = false;
    }
    return b->gpu;
  }
NativeGameRenderer::Impl::UpSlice NativeGameRenderer::Impl::alloc_up(const void *src, uint32_t bytes) {
    VkDeviceSize aligned_offset = (up_arena.offset + 15) & ~VkDeviceSize(15);
    if (!up_arena.buffer || bytes > up_arena.capacity - aligned_offset) {
      VkDeviceSize next_capacity =
          std::max<VkDeviceSize>(256 * 1024, bytes);
      if (up_arena.capacity)
        next_capacity =
            std::max<VkDeviceSize>(next_capacity, up_arena.capacity * 2);
      auto g = std::make_shared<GpuBuffer>();
      g->r = &renderer;
      g->id = renderer.create_buffer(next_capacity,
                                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                         VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
      up_arena.buffer = std::move(g);
      up_arena.capacity = next_capacity;
      aligned_offset = 0;
    }
    renderer.write_buffer(up_arena.buffer->id, aligned_offset,
                          {static_cast<const std::byte *>(src), bytes});
    up_arena.offset = aligned_offset + bytes;
    return {up_arena.buffer, aligned_offset};
  }
std::shared_ptr<NativeGameRenderer::Impl::Texture>
NativeGameRenderer::Impl::new_texture(uint32_t kind, uint32_t w, uint32_t h, uint32_t levels,
              uint32_t usage, uint32_t fmt, uint32_t pool,
              VkSampleCountFlagBits samples) {
    if (!w || !h || w > 16384 || h > 16384)
      throw std::invalid_argument("Texture extent");
    if (fmt == 28 && (usage & 1))
      throw std::invalid_argument("A8 color attachment output is unsupported");
    auto t = std::make_shared<Texture>();
    t->free_low = cb.free_low;
    t->id = next_id++;
    t->kind = kind;
    t->width = w;
    t->height = h;
    t->usage = usage;
    t->format = fmt;
    t->pool = pool;
    t->samples = samples;
    t->faces = kind == MGR_GFX_CUBE ? 6 : 1;
    if (!levels) {
      levels = 1;
      for (uint32_t edge = std::max(w, h); edge > 1; edge >>= 1)
        ++levels;
    }
    t->levels = levels;
    if (levels > 15)
      throw std::invalid_argument("Texture levels");
    auto format = legacy::format(fmt);
    t->depth = bool(format.aspects &
                    (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
    t->render_target = (usage & 3) != 0;
    for (uint32_t face = 0; face < t->faces; ++face)
      for (uint32_t level = 0; level < levels; ++level) {
        CpuLevel c;
        c.width = std::max(1u, w >> level);
        c.height = std::max(1u, h >> level);
        if (!t->depth) {
          auto block = upload_block(format.linear);
          c.pitch = ((c.width + block.width - 1) / block.width) * block.bytes;
          c.size = c.pitch * ((c.height + block.height - 1) / block.height);
        }
        t->cpu.push_back(std::move(c));
      }
    if (kind != MGR_GFX_SURFACE) {
      t->shell = make(kind, t->id);
      textures[t->id] = t;
    }
    return t;
  }
uint32_t NativeGameRenderer::Impl::new_surface(const std::shared_ptr<Texture> &t, uint32_t level,
                       uint32_t face) {
    if (level >= t->levels || face >= t->faces)
      throw std::invalid_argument("Surface subresource");
    uint32_t id = next_id++;
    auto s = std::make_shared<Surface>();
    s->texture = t;
    s->level = level;
    s->face = face;
    s->parent_shell = t->shell;
    retain(s->parent_shell);
    s->release_parent = [this](uint32_t parent) { drop(parent); };
    s->shell = make(MGR_GFX_SURFACE, id);
    surfaces[id] = s;
    return s->shell;
  }
void NativeGameRenderer::Impl::native_texture(const std::shared_ptr<Texture> &t) {
    t->astc_disabled=true;
    if(t->gpu && t->gpu->astc) {
      // Queued draws own their old immutable image. Recreate native BC from
      // the unchanged guest shadow for copy/readback/mutation operations.
      t->gpu.reset();t->spare_gpu.clear();t->dirty=true;
    }
  }
std::shared_ptr<NativeGameRenderer::Impl::GpuImage> NativeGameRenderer::Impl::cached_astc_texture(const std::shared_ptr<Texture> &t) {
    const char *cache=std::getenv("MGR_NATIVE_ASTC_CACHE");
    const char *dump=std::getenv("MGR_NATIVE_TEXTURE_DUMP");
    if((!cache || !*cache) && (!dump || !*dump))return {};
    if(t->astc_disabled || t->usage || t->render_target || t->depth ||
       t->samples!=VK_SAMPLE_COUNT_1_BIT || !astc_source_format(t->format))return {};
    try {
      std::vector<std::byte> raw;
      for(auto &c:t->cpu) {
        if(c.locked || c.pending_readback || (!c.low && c.shadow.size()<c.size))return {};
        if(c.size>64*1024*1024-raw.size())return {};
        const auto *bytes=c.low?ptr<const std::byte>(c.low):c.shadow.data();
        raw.insert(raw.end(),bytes,bytes+c.size);
      }
      auto source=texture_source(t->width,t->height,t->levels,t->faces,t->format,raw);
      t->astc_key=texture_hex(texture_digest(source));
      if(dump && *dump) {
        std::filesystem::path dir(dump);std::filesystem::create_directories(dir);
        auto path=dir/(t->astc_key+".src");
        if(!std::filesystem::exists(path)) {
          auto tmp=dir/(t->astc_key+".tmp");
          std::ofstream file(tmp,std::ios::binary);
          file.write(reinterpret_cast<const char *>(source.data()),source.size());
          file.close();if(!file)throw std::runtime_error("Texture dump write");
          std::filesystem::rename(tmp,path);
          std::fprintf(stderr,"[MGR ASTC source] key=%s extent=%ux%u mips=%u faces=%u format=%u bytes=%zu\n",
            t->astc_key.c_str(),t->width,t->height,t->levels,t->faces,t->format,raw.size());
        }
      }
      if(!astc_runtime_enabled || !cache || !*cache || !d.caps.astc_ldr)return {};
      auto replacement=read_astc_cache(cache,t->astc_key,t->width,t->height,t->levels,t->faces,t->format);
      if(!replacement)return {};
      ImageSpec spec;spec.width=t->width;spec.height=t->height;
      spec.mips=t->levels;spec.layers=t->faces;spec.cube=t->faces==6;
      spec.format=replacement->linear;spec.srgb_format=replacement->srgb;
      spec.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      for(auto format:{spec.format,spec.srgb_format}) {
        VkFormatProperties props{};d.vk.GetPhysicalDeviceFormatProperties(d.physical,format,&props);
        constexpr VkFormatFeatureFlags need=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_TRANSFER_DST_BIT|VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        if((props.optimalTilingFeatures&need)!=need)return {};
      }
      auto g=std::make_shared<GpuImage>();g->r=&renderer;
      g->id=renderer.create_image(spec);g->astc=true;
      g->upload_data=std::move(replacement->data);g->upload_regions=std::move(replacement->regions);
      std::fprintf(stderr,"[MGR ASTC hit] key=%s extent=%ux%u mips=%u faces=%u vkformat=%u source_bytes=%zu astc_bytes=%zu\n",
        t->astc_key.c_str(),t->width,t->height,t->levels,t->faces,uint32_t(spec.format),raw.size(),g->upload_data.size());
      return g;
    } catch(const std::exception &e) {
      if(astc_diagnostics++<16)std::fprintf(stderr,"[MGR ASTC fallback] %s\n",e.what());
      return {};
    }
  }
std::shared_ptr<NativeGameRenderer::Impl::GpuImage> NativeGameRenderer::Impl::gpu_texture(const std::shared_ptr<Texture> &t) {
    if (!t->gpu || (t->dirty && !t->render_target)) {
      if(auto cached=cached_astc_texture(t)) {
        t->gpu=std::move(cached);t->spare_gpu.clear();t->dirty=false;return t->gpu;
      }
      if(t->gpu && t->gpu->astc) {t->gpu.reset();t->spare_gpu.clear();}
      auto fill_upload = [&](const std::shared_ptr<GpuImage> &g) {
        g->uniform.reset();
        g->upload_alpha_one = false;
        g->depth_clear_bits.reset();
        g->upload_data.clear();
        g->upload_regions.clear();
        for (uint32_t face = 0; face < t->faces; ++face)
          for (uint32_t level = 0; level < t->levels; ++level) {
            auto &c = t->cpu[face * t->levels + level];
            resolve_readback(c);
            // VkBufferImageCopy offsets need four-byte alignment even when
            // the preceding tiny R8/16-bit mip or cube face ends earlier.
            size_t at = (g->upload_data.size() + 3) & ~size_t(3);
            g->upload_data.resize(at + c.size);
            if (c.low)
              std::memcpy(g->upload_data.data() + at, ptr<void>(c.low), c.size);
            else if (!c.shadow.empty())
              std::memcpy(g->upload_data.data() + at, c.shadow.data(), c.size);
            VkBufferImageCopy r{};
            r.bufferOffset = at;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
            r.imageExtent = {c.width, c.height, 1};
            g->upload_regions.push_back(r);
          }
        // Bound optional scanning cost; the targeted320x176overlay and128x128
        // BC1noise fit this budget. Larger versions retain their original path.
        if (g->upload_data.size()<=256*1024)
          g->upload_alpha_one=uploaded_alpha_one(legacy::format(t->format).linear,
                                                g->upload_data,g->upload_regions);
      };
      if (t->gpu && !t->depth && !t->render_target &&
          t->gpu.use_count() == 1) {
        fill_upload(t->gpu);
        t->dirty = false;
        return t->gpu;
      }
      if (cache_versions && t->gpu && !t->depth && !t->render_target) {
        for (auto &spare : t->spare_gpu) {
          if (spare.use_count() != 1)
            continue;
          fill_upload(spare);
          std::swap(spare, t->gpu);
          t->dirty = false;
          return t->gpu;
        }
      }
      ImageSpec spec;
      spec.width = t->width;
      spec.height = t->height;
      spec.mips = t->levels;
      spec.layers = t->faces;
      spec.samples = t->samples;
      spec.multisampled_to_single = d.caps.multisampled_to_single &&
                                    t->render_target && !t->depth &&
                                    t->samples == VK_SAMPLE_COUNT_1_BIT;
      spec.cube = t->faces == 6;
      auto fmt = legacy::format(t->format);
      spec.format = fmt.linear;
      spec.srgb_format = fmt.srgb;
      spec.sampled_components = fmt.components;
      spec.aspects = fmt.aspects;
      if (t->depth)
        spec.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT;
      else
        spec.usage =
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            (t->render_target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                    VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
                              : 0);
      auto g = std::make_shared<GpuImage>();
      g->r = &renderer;
      g->id = renderer.create_image(spec);
      if (!t->render_target && !t->depth)
        fill_upload(g);
      if (cache_versions && t->gpu && !t->depth && !t->render_target)
        t->spare_gpu.push_back(t->gpu);
      t->gpu = g;
      t->dirty = false;
    }
    return t->gpu;
  }
std::shared_ptr<NativeGameRenderer::Impl::GpuImage> NativeGameRenderer::Impl::null_image(uint8_t dimension) {
    if (dimension != 1 && dimension != 2)
      throw std::invalid_argument(
          "NULL sampler requires proven2D/cube dimension");
    auto &cached = null_images[dimension - 1];
    if (!cached) {
      ImageSpec spec;
      spec.format = VK_FORMAT_R8G8B8A8_UNORM;
      spec.layers = dimension == 2 ? 6 : 1;
      spec.cube = dimension == 2;
      spec.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      auto image = std::make_shared<GpuImage>();
      image->r = &renderer;
      image->id = renderer.create_image(spec);
      std::vector<std::byte> bytes(spec.layers * 4);
      for (uint32_t face = 0; face < spec.layers; ++face)
        bytes[face * 4 + 3] = std::byte{255};
      VkBufferImageCopy region{};
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, spec.layers};
      region.imageExtent = {1, 1, 1};
      retire(); // one-time synchronous upload needs retired batches
      renderer.upload_image(image->id, bytes, {&region, 1});
      cached = std::move(image);
    }
    if (!null_sampler) {
      // NULL texture sampling is the constant API value, independent of border
      // colors, addressing, filtering and LOD supplied for a real texture.
      VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      info.magFilter = info.minFilter = VK_FILTER_NEAREST;
      info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      info.addressModeU = info.addressModeV = info.addressModeW =
          VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      info.maxAnisotropy = 1;
      null_sampler = renderer.create_sampler(info);
    }
    return cached;
  }
SurfaceDesc NativeGameRenderer::Impl::desc(const std::shared_ptr<Surface> &s) {
    auto &t = *s->texture;
    return {t.format,
            1,
            t.usage,
            t.pool,
            t.samples == VK_SAMPLE_COUNT_1_BIT ? 0u : uint32_t(t.samples),
            0,
            std::max(1u, t.width >> s->level),
            std::max(1u, t.height >> s->level)};
  }
void NativeGameRenderer::Impl::lock_level(const std::shared_ptr<Texture> &t, uint32_t level,
                  uint32_t face, uint32_t locked, uint32_t rect,
                  uint32_t flags) {
    if (level >= t->levels || face >= t->faces || t->depth ||
        t->samples != VK_SAMPLE_COUNT_1_BIT)
      throw std::invalid_argument("Unsupported locked subresource");
    if(t->gpu && !(flags&0x10))native_texture(t);
    auto &c = t->cpu[face * t->levels + level];
    if (c.locked)
      throw std::invalid_argument("Texture subresource already locked");
    resolve_readback(c);
    auto block = upload_block(legacy::format(t->format).linear);
    uint32_t offset = 0;
    if (rect) {
      auto r = *ptr<Rect>(rect);
      if (r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top ||
          uint32_t(r.right) > c.width || uint32_t(r.bottom) > c.height ||
          r.left % int(block.width) || r.top % int(block.height))
        throw std::invalid_argument("Lock rectangle");
      offset = (uint32_t(r.top) / block.height) * c.pitch +
               (uint32_t(r.left) / block.width) * block.bytes;
    }
    if (!c.low) {
      c.low = cb.allocate_low(c.size);
      if (c.shadow.empty())
        std::memset(ptr<void>(c.low), 0, c.size);
      else
        std::memcpy(ptr<void>(c.low), c.shadow.data(), c.size);
    }
    if (t->render_target && (flags & 0x10))
      readback(t, level, face, c);
    *ptr<LockedRect>(locked) = {int32_t(c.pitch), c.low + offset};
    c.locked = true;
    if (!(flags & 0x10))
      t->dirty = true;
  }
void NativeGameRenderer::Impl::unlock_level(const std::shared_ptr<Texture> &t, uint32_t level,
                    uint32_t face) {
    if (level >= t->levels || face >= t->faces)
      throw std::invalid_argument("Unsupported unlocked subresource");
    auto &c = t->cpu[face * t->levels + level];
    if (!c.locked)
      throw std::invalid_argument("Texture subresource is not locked");
    if (cb.free_low && !(t->usage & 0x200)) {
      c.shadow.resize(c.size);
      std::memcpy(c.shadow.data(), ptr<void>(c.low), c.size);
      cb.free_low(c.low);
      c.low = 0;
    }
    c.locked = false;
    t->dirty = true;
  }
void NativeGameRenderer::Impl::readback(const std::shared_ptr<Texture> &t, uint32_t level,
                uint32_t face, CpuLevel &c) {
    if (t->samples != VK_SAMPLE_COUNT_1_BIT)
      throw std::invalid_argument(
          "Multisampled image readback requires resolve");
    native_texture(t);
    flush(0, "readback");
    auto gpu = gpu_texture(t);
    auto batch = renderer.begin_batch(1);
    if (!gpu->upload_data.empty())
      batch->upload_image(gpu->id, gpu->upload_data, gpu->upload_regions);
    batch->transition(
        gpu->id, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    auto b = d.create_buffer(c.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
    copy.imageExtent = {c.width, c.height, 1};
    d.vk.CmdCopyImageToBuffer(batch->command(), renderer.image(gpu->id).handle,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.handle, 1,
                              &copy);
    d.buffer_barrier(batch->command(), b.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    batch->transition(gpu->id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_COPY_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    batch->submit();
    retire();
    std::vector<std::byte>{}.swap(gpu->upload_data);
    gpu->upload_regions.clear();
    if (c.low)
      b.read(0, {ptr<std::byte>(c.low), c.size});
    else {
      c.shadow.resize(c.size);
      b.read(0, c.shadow);
    }
  }
void NativeGameRenderer::Impl::finish_readback(const std::shared_ptr<PendingReadback> &pending) {
    if (!pending->staging.handle)
      return;
    if (!pending->submission_sequence) {
      if (active_occlusion)
        throw std::invalid_argument("Cannot observe queued readback inside an active query");
      flush(0, "readback_observation");
    }
    if (!pending->submission_sequence)
      throw std::logic_error("Readback observation has no submission");
    if (!renderer.submission_complete(pending->submission_sequence))
      retire();
    pending->result.resize(pending->staging.size);
    pending->staging.read(0, pending->result);
    pending->staging = {};
  }
void NativeGameRenderer::Impl::resolve_readback(CpuLevel &level) {
    if (!level.pending_readback)
      return;
    auto pending = level.pending_readback;
    finish_readback(pending);
    if (pending->result.size() != level.size)
      throw std::logic_error("Readback result size differs from CPU subresource");
    if (level.low)
      std::memcpy(ptr<void>(level.low), pending->result.data(), level.size);
    else
      level.shadow = std::move(pending->result);
    level.pending_readback.reset();
  }
void NativeGameRenderer::Impl::queue_readback(const std::shared_ptr<Surface> &source, CpuLevel &level) {
    native_texture(source->texture);
    if (active_occlusion)
      throw std::invalid_argument("GetRenderTargetData inside active occlusion query");
    VkDeviceSize staging_bytes = 0;
    size_t kept = 0;
    for (auto &weak : pending_readbacks)
      if (auto pending = weak.lock()) {
        staging_bytes += pending->staging.size;
        pending_readbacks[kept++] = weak;
      }
    pending_readbacks.resize(kept);
    if (level.size > readback_staging_budget ||
        staging_bytes > readback_staging_budget - level.size) {
      // Materialize all existing exact copies before allocating more staging.
      // This only stalls under memory pressure, never substitutes old pixels.
      for (auto &weak : pending_readbacks)
        if (auto pending = weak.lock())
          finish_readback(pending);
    }
    if (level.size > readback_staging_budget) {
      level.pending_readback.reset();
      readback(source->texture, source->level, source->face, level);
      return;
    }
    auto pending = std::make_shared<PendingReadback>();
    pending->staging = d.create_buffer(level.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    FrameOp op;
    op.kind = FrameOp::ReadbackKind;
    op.source = source;
    op.copy_source = gpu_texture(source->texture);
    op.readback = pending;
    frame.push_back(std::move(op));
    level.pending_readback = pending;
    pending_readbacks.push_back(pending);
  }
void NativeGameRenderer::Impl::refresh_bound_readback(uint32_t slot) {
    bool pending = false;
    if (state.textures[slot])
      for (const auto &level : texture(state.textures[slot])->cpu)
        pending |= bool(level.pending_readback);
    if (pending)
      bound_readback_mask |= 1u << slot;
    else
      bound_readback_mask &= ~(1u << slot);
  }
void NativeGameRenderer::Impl::refresh_bound_readbacks() {
    for (uint32_t slot = 0; slot < state.textures.size(); ++slot)
      refresh_bound_readback(slot);
  }
void NativeGameRenderer::Impl::resolve_bound_readbacks() {
    // Resolve before emplacing a Draw FrameOp: observation may flush the
    // preceding frame, invalidating any references into frame/const_arena.
    while (bound_readback_mask) {
      uint32_t slot = std::countr_zero(bound_readback_mask);
      for (auto &level : texture(state.textures[slot])->cpu)
        resolve_readback(level);
      bound_readback_mask &= ~(1u << slot);
    }
  }

} // namespace mgr::vulkan
