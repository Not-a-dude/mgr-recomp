#include "game_renderer_impl.h"

namespace mgr::vulkan {
void NativeGameRenderer::Impl::gather_softpt_quads(bool detail) {
    if (!softpt_gather_enabled || half_softpt_mode != 0 || sp_batch_enabled || menu_ab_mode)
      return;
    auto eligible = [&](const FrameOp &op) {
      if (op.kind != FrameOp::DrawKind || op.active_query || !op.vs || !op.ps ||
          op.vs->normal.softpt_gather_spirv.empty() ||
          op.ps->normal.softpt_gather_spirv.empty() || op.draw.index_buffer ||
          op.draw.count != 4 || op.draw.instances != 1 || op.draw.first_instance ||
          op.draw.base_vertex || op.draw_stream_count != 1)
        return false;
      const auto &base = base_pipeline_storage[op.base_pipeline];
      const auto &spec = base.spec;
      return !base.alpha_test && !base.point_sprite && !spec.primitive_restart &&
          spec.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP &&
          spec.bindings.size() == 1 && spec.bindings[0].binding == 0 &&
          spec.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX &&
          spec.bindings[0].stride && op.draw_streams[0].binding == 0 &&
          spec.attributes.size() == 2 &&
          spec.attributes[0].location == 0 && spec.attributes[1].location == 1 &&
          spec.attributes[0].binding == 0 && spec.attributes[1].binding == 0 &&
          d.caps.properties.limits.maxVertexInputAttributes >= 10;
    };
    auto same_state = [&](const FrameOp &a, const FrameOp &b) {
      return eligible(b) && a.base_pipeline == b.base_pipeline &&
          a.vs == b.vs && a.ps == b.ps && a.targets == b.targets && a.depth == b.depth &&
          a.srgb_write == b.srgb_write &&
          a.draw.vertex_textures == b.draw.vertex_textures &&
          a.draw.fragment_textures == b.draw.fragment_textures &&
          a.draw.correction == b.draw.correction &&
          a.draw.blend_constants == b.draw.blend_constants &&
          a.draw.stencil_reference == b.draw.stencil_reference &&
          !std::memcmp(&a.draw.viewport, &b.draw.viewport, sizeof(VkViewport)) &&
          !std::memcmp(&a.draw.scissor, &b.draw.scissor, sizeof(VkRect2D));
    };
    auto read_constant = [&](const ConstantUsage &usage, uint32_t offset,
                             uint32_t size, uint32_t index, std::byte *out) {
      uint32_t cursor = 0;
      for (const auto &span : usage.spans) {
        if (index * 16 >= span.offset && index * 16 + 16 <= span.offset + span.size) {
          const uint32_t relative = cursor + index * 16 - span.offset;
          if (relative + 16 > size || uint64_t(offset) + relative + 16 > const_arena.size())
            return false;
          std::memcpy(out, const_arena.data() + offset + relative, 16);
          return true;
        }
        cursor += span.size;
      }
      return false;
    };
    uint32_t batches = 0, original_draws = 0;
    size_t kept = 0;
    for (size_t i = 0; i < frame.size();) {
      auto &first = frame[i];
      size_t end = i + 1;
      if (eligible(first)) {
        while (end < frame.size() && end - i < 1024 && same_state(first, frame[end]))
          ++end;
        const auto &spec = base_pipeline_storage[first.base_pipeline].spec;
        const uint32_t source_stride = spec.bindings[0].stride;
        const uint32_t constant_offset = (source_stride + 15u) & ~15u;
        const uint32_t stride = constant_offset + 8 * 16;
        bool valid = end > i + 1 && source_stride <= 2048 &&
            stride <= d.caps.properties.limits.maxVertexInputBindingStride &&
            constant_offset + 7 * 16 <= d.caps.properties.limits.maxVertexInputAttributeOffset;
        std::vector<std::byte> vertices;
        std::vector<uint32_t> indices;
        if (valid) {
          vertices.resize((end - i) * 4 * stride);
          indices.reserve((end - i) * 6);
        }
        // Validate and gather the whole run before changing any packet. No
        // grouping across queries, copies, state changes or intervening draws.
        for (size_t at = i; valid && at < end; ++at) {
          const auto &op = frame[at];
          const auto &stream = op.draw_streams[0];
          const auto &buffer = renderer.buffer(stream.buffer);
          const uint64_t begin = stream.offset + uint64_t(op.draw.first) * source_stride;
          if (!buffer.mapped || begin > buffer.size || 4ull * source_stride > buffer.size - begin) {
            valid = false;
            break;
          }
          std::array<std::byte, 128> constants{};
          for (uint32_t k = 0; k < 4; ++k) {
            constexpr uint32_t fs_slots[] = {185, 193, 194, 184};
            valid &= read_constant(op.vs->normal_usage, op.vc_offset, op.vc_size,
                                   24 + k, constants.data() + k * 16);
            valid &= read_constant(op.ps->normal_usage, op.pc_offset, op.pc_size,
                                   fs_slots[k], constants.data() + 64 + k * 16);
          }
          const uint32_t q = uint32_t(at - i);
          for (uint32_t v = 0; v < 4; ++v) {
            auto *dst = vertices.data() + (q * 4 + v) * stride;
            std::memcpy(dst, static_cast<const std::byte *>(buffer.mapped) + begin + v * source_stride,
                        source_stride);
            std::memcpy(dst + constant_offset, constants.data(), constants.size());
          }
          for (uint32_t v : {0u, 1u, 2u, 2u, 1u, 3u})
            indices.push_back(q * 4 + v);
        }
        if (valid) {
          auto found = softpt_gather_pipelines.find(first.base_pipeline);
          if (found == softpt_gather_pipelines.end()) {
            auto make_shader = [](const std::shared_ptr<Shader> &original) {
              auto result = std::make_shared<Shader>();
              result->normal.debug_label = original->normal.debug_label + ":gather";
              result->normal.spirv = original->normal.softpt_gather_spirv;
              result->normal.sampler_mask = original->normal.sampler_mask;
              result->normal.sampler_dimensions = original->normal.sampler_dimensions;
              result->normal.color0_output = original->normal.color0_output;
              return result;
            };
            GatherPipeline gathered{uint32_t(base_pipeline_storage.size()),
                                    make_shader(first.vs), make_shader(first.ps)};
            auto variant = base_pipeline_storage[first.base_pipeline];
            variant.spec.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            variant.spec.bindings[0].stride = stride;
            for (uint32_t k = 0; k < 8; ++k)
              variant.spec.attributes.push_back({2 + k, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
                                                  constant_offset + k * 16});
            // Shader owners in this cache outlive all derived pipeline spans.
            variant.spec.vertex = gathered.vs->normal.spirv;
            variant.spec.fragment = gathered.ps->normal.spirv;
            base_pipeline_storage.push_back(std::move(variant));
            found = softpt_gather_pipelines.emplace(first.base_pipeline, std::move(gathered)).first;
          }
          auto vb = alloc_up(vertices.data(), uint32_t(vertices.size()));
          auto ib = alloc_up(indices.data(), uint32_t(indices.size() * sizeof(uint32_t)));
          const auto &gathered = found->second;
          first.base_pipeline = gathered.base;
          first.vs = gathered.vs;
          first.ps = gathered.ps;
          first.vc_size = first.pc_size = 0;
          first.draw_streams[0] = {vb.buffer->id, vb.offset, 0};
          first.draw.index_buffer = ib.buffer->id;
          first.draw.index_offset = ib.offset;
          first.draw.index_type = VK_INDEX_TYPE_UINT32;
          first.draw.count = uint32_t(indices.size());
          first.draw.first = 0;
          first.draw.base_vertex = 0;
          first.buffer_keep_count = 0;
          first.buffer_keep[first.buffer_keep_count++] = pin_buffer(vb.buffer);
          first.buffer_keep[first.buffer_keep_count++] = pin_buffer(ib.buffer);
          first.uniform_samplers = {};
          first.post_unit_mask = 0;
          first.rgb_half_enabled = first.chain_half_enabled = false;
          ++batches;
          original_draws += uint32_t(end - i);
        } else {
          end = i + 1;
        }
      }
      if (kept != i)
        frame[kept] = std::move(first);
      ++kept;
      i = end;
    }
    frame.resize(kept);
    if (detail)
      std::fprintf(stderr,
          "[MGR Vulkan SP GATHER] frame=%llu original_draws=%u batches=%u fragment_storage_reads=0\n",
          static_cast<unsigned long long>(frames), original_draws, batches);
  }
const legacy::ResolvedState &NativeGameRenderer::Impl::resolved(uint32_t topology) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < 4; ++i)
      if (state.targets[i])
        n = i + 1;
    VkSampleCountFlagBits target0_samples =
        state.targets[0] ? surface(state.targets[0])->texture->samples
                         : VK_SAMPLE_COUNT_1_BIT;
    bool has_vs = state.vs != 0, has_ps = state.ps != 0;
    if (resolved_cache.valid && resolved_cache.rs_gen == rs_generation &&
        resolved_cache.topology == topology &&
        resolved_cache.target_count == n &&
        resolved_cache.target0_samples == target0_samples &&
        resolved_cache.has_vs == has_vs && resolved_cache.has_ps == has_ps)
      return resolved_cache.value;
    legacy::RenderState value;
    bool unsupported = false;
    state.rs.for_each([&](uint32_t key, uint32_t v) {
      if (unsupported)
        return;
      // This path requires bound programmable VS/PS. Accept only exact
      // semantics that Vulkan already implements here.
      if (key == 136 && v == 1) // CLIPPING: native clip-volume clipping.
        return;
      if (key == 162 &&
          (v == 1 ||
           (v == 0 && surface(state.targets[0])->texture->samples ==
                          VK_SAMPLE_COUNT_1_BIT))) // MULTISAMPLEANTIALIAS: one
                                                   // sample either way.
        return;
      if (key == 163 && v == UINT32_MAX) // Full sample write mask.
        return;
      if (key == 16 && v == 1 && topology >= 4 && topology <= 6)
        return; // LASTPIXEL applies to lines, never triangle rasterization.
      if (key == 60 && state.ps)
        return; // TEXTUREFACTOR is an unused fixed-function PS input.
      if (key >= 128 && key <= 135 && v == 0 && state.vs)
        return; // No texture-coordinate wrapping requested.
      if (!value.try_set(key, v)) {
        // Fixed-function lighting/material processing is bypassed by
        // programmable VS/PS.
        if (key == 137 || key == 139 || key == 141 || key == 142 ||
            key == 143 || key == 145 || key == 146 || key == 147 ||
            key == 148 || key == 151 || key == 152 || key == 154 ||
            key == 155 || key == 156 || key == 157 || key == 158 ||
            key == 161 || key == 166)
          return;
        if ((key == 26 || key == 29 || key == 34 || key == 35 || key == 36 ||
             key == 37 || key == 38 || key == 48 || key == 170 || key == 176 ||
             key == 178 || key == 180 || key == 183 || key == 184 ||
             key == 185 || key == 186 || key == 187 || key == 188 ||
             key == 189 || key == 191 || key == 193 || key == 194 ||
             key == 195 || key == 196 || key == 197 || key == 198 ||
             key == 199 || key == 200 || key == 201 || key == 202 ||
             key == 203 || key == 204 || key == 205) &&
            !v)
          return;
        value.set(key, v);
      }
    });
    resolved_cache.value = value.resolve(n, false);
    resolved_cache.rs_gen = rs_generation;
    resolved_cache.topology = topology;
    resolved_cache.target_count = n;
    resolved_cache.target0_samples = target0_samples;
    resolved_cache.has_vs = has_vs;
    resolved_cache.has_ps = has_ps;
    resolved_cache.valid = true;
    return resolved_cache.value;
  }
const NativeGameRenderer::Impl::SamplerCacheEntry &NativeGameRenderer::Impl::sampler_entry(uint32_t i) {
    auto &entry = sampler_cache[i];
    if (entry.valid)
      return entry;
    legacy::SamplerState s;
    state.sampler[i].for_each([&](uint32_t k, uint32_t v) { s.set(k, v); });
    auto info = s.resolve({d.caps.anisotropy, d.caps.sampler_mirror_clamp,
                           d.caps.properties.limits.maxSamplerAnisotropy,
                           d.caps.properties.limits.maxSamplerLodBias});
    if (bilinear_mip_enabled &&
        info.info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR)
      info.info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.info.anisotropyEnable = VK_FALSE;
    info.info.maxAnisotropy = 1.0f;
    std::string key(reinterpret_cast<const char *>(&info.info.flags),
                    sizeof(info.info) - offsetof(VkSamplerCreateInfo, flags));
    auto found = samplers.find(key);
    ResourceId id;
    if (found != samplers.end()) {
      id = found->second;
    } else {
      id = renderer.create_sampler(info.info);
      samplers.emplace(std::move(key), id);
    }
    entry.id = id;
    entry.info = info.info;
    entry.srgb_texture = info.srgb_texture;
    entry.valid = true;
    return entry;
  }
void NativeGameRenderer::Impl::enqueue_draw(uint32_t topology, uint32_t start, uint32_t primitive_count,
                    bool indexed, int32_t base_vertex,
                    const UpOverride *up) {
    if (prefer_main_big_cores && frames >= 120) {
      thread_local const pid_t tid = gettid();
      if (tid != getpid() && render_placement_tid.load(std::memory_order_relaxed) != tid) {
        if (render_placement_tid.exchange(tid, std::memory_order_relaxed) != tid) {
          const auto placement = prefer_high_capacity_current_thread();
          std::fprintf(stderr,
              "[MGR Vulkan RENDER THREAD PLACEMENT] tid=%d frame=%llu attempted=%u "
              "changed=%u error=%d reason=%s\n",
              int(placement.tid), static_cast<unsigned long long>(frames),
              placement.attempted ? 1u : 0u, placement.changed ? 1u : 0u,
              placement.error, placement.reason);
        }
      }
    }
    if (!state.vs || !state.ps || !state.decl)
      throw std::invalid_argument(
          "Programmable draw requires VS, PS and declaration");
    auto prim = legacy::primitive(topology, primitive_count);
    if (!prim.element_count)
      return;
    resolve_bound_readbacks();
    struct FrameRollback {
      std::vector<FrameOp> &ops;
      bool active = true;
      ~FrameRollback() {
        if (active)
          ops.pop_back();
      }
    };
    FrameOp &op = frame.emplace_back();
    FrameRollback rollback{frame};
    op.kind = FrameOp::DrawKind;
    op.vs = shader(state.vs);
    op.ps = shader(state.ps);
    const auto &rs = resolved(topology);
    op.active_query = active_occlusion != 0;
    op.rgb_half_enabled = rgb_half_enabled;
    op.chain_half_enabled = chain_half_enabled;
    if (op.ps->normal.model_half_candidate) {
      op.rgb_half_enabled = model_half_enabled;
      op.chain_half_enabled = model_half_enabled;
    }
    if (op.ps->is_postprocess_chain) {
      op.rgb_half_enabled = post_chain_enabled || op.ps->postprocess_had_rgb_half;
      op.chain_half_enabled = post_chain_enabled;
      if (post_chain_enabled) {
        if ((op.ps->normal_post_unit_specs&1) &&
            std::all_of(state.pc.c[188].begin(),state.pc.c[188].end(),
                        [](float x){return bits(x)==0x3f800000u;})) op.post_unit_mask|=1;
        if ((op.ps->normal_post_unit_specs&2) && bits(state.pc.c[187][3])==0x3f800000u)
          op.post_unit_mask|=2;
        if ((op.ps->normal_post_unit_specs&4) && bits(state.pc.c[184][0])==0 &&
            bits(state.pc.c[184][1])==0x3f800000u && bits(state.pc.c[184][2])==0 &&
            bits(state.pc.c[184][3])==0x3f800000u) op.post_unit_mask|=4;
        if ((op.ps->normal_post_unit_specs&8) && bits(state.pc.c[184][2])==0 &&
            bits(state.pc.c[184][3])==0x3f800000u) op.post_unit_mask|=8;
      }
    }
    if (water_params_enabled) {
      if ((op.ps->normal_post_unit_specs&16) && bits(state.pc.c[44][0])==0x3f800000u &&
          bits(state.pc.c[44][1])==0x3f800000u && bits(state.pc.c[44][2])==0x3f4ccccdu &&
          bits(state.pc.c[44][3])==0x3f4ccccdu) op.post_unit_mask|=16;
      if ((op.ps->normal_post_unit_specs&32) && bits(state.pc.c[45][0])==0x42700000u &&
          bits(state.pc.c[45][1])==0x43960000u && bits(state.pc.c[45][2])==0)
        op.post_unit_mask|=32;
    }
    op.shadow_clip_policy = shadow_clip_policy;
    VkSampleCountFlagBits samples = surface(state.targets[0])->texture->samples;
    for (uint32_t i = 0; i < 4; ++i)
      if (state.targets[i]) {
        op.targets[i] = surface(state.targets[i]);
        gpu_texture(op.targets[i]->texture);
      }
    // With depth testing disabled D3D9 performs no depth writes, even when
    // ZWRITEENABLE remains set. An inactive bound depth surface imposes no
    // framebuffer sample/extent requirement on this programmable draw.
    if (state.depth && (rs.pipeline.depth_test || rs.pipeline.stencil_test)) {
      op.depth = surface(state.depth);
      gpu_texture(op.depth->texture);
    }
    if (op.depth && samples == VK_SAMPLE_COUNT_1_BIT &&
        op.depth->texture->samples != VK_SAMPLE_COUNT_1_BIT &&
        d.caps.multisampled_to_single &&
        std::all_of(op.targets.begin(), op.targets.end(),
                    [](const auto &target) {
                      return !target ||
                             target->texture->samples == VK_SAMPLE_COUNT_1_BIT;
                    }))
      samples = op.depth->texture->samples;
    op.srgb_write = rs.srgb_write;
    uint32_t vs_id = op.vs->shell ? object_id(state.vs) : 0;
    uint32_t ps_id = op.ps->shell ? object_id(state.ps) : 0;
    uint32_t decl_id = object_id(state.decl);
    const auto &decl = declarations.at(decl_id);
    VertexLayoutKey vl_key{decl_id, vs_id, 0, {}};
    for (uint32_t i = 0; i < 16; ++i) {
      if (i == 0 && up) {
        vl_key.stream_mask |= 1u;
        vl_key.strides[0] = up->vertex_stride;
        continue;
      }
      if (state.streams[i].shell) {
        auto &s = state.streams[i];
        if (s.frequency != 1)
          throw std::invalid_argument(
              "Instanced stream frequency requires divisor path");
        vl_key.stream_mask |= uint16_t(1u << i);
        vl_key.strides[i] = s.stride;
      }
    }
    auto vl_it = vertex_layout_cache.find(vl_key);
    if (vl_it == vertex_layout_cache.end()) {
      std::vector<legacy::StreamLayout> stream_layout;
      for (uint32_t i = 0; i < 16; ++i)
        if (vl_key.stream_mask & (1u << i))
          stream_layout.push_back(
              {i, vl_key.strides[i], VK_VERTEX_INPUT_RATE_VERTEX});
      legacy::VertexLayout computed;
      try {
        computed = legacy::vertex_layout(
          decl->elements, op.vs->normal.inputs, stream_layout, [&](VkFormat f) {
            auto it = vertex_format_support.find(f);
            if (it != vertex_format_support.end())
              return it->second;
            VkFormatProperties p{};
            d.vk.GetPhysicalDeviceFormatProperties(d.physical, f, &p);
            bool supported =
                bool(p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
            vertex_format_support.emplace(f, supported);
            return supported;
          }, true);
      } catch (const std::invalid_argument &error) {
        std::ostringstream message;
        message << error.what() << " VS=" << op.vs->normal.debug_label
                << " PS=" << op.ps->normal.debug_label
                << " decl=" << decl_id << " fvf=" << state.fvf
                << " vertex_binding_method=" << state.vertex_binding_method
                << " declaration=";
        for (const auto &e : decl->elements)
          message << '[' << e.stream << ',' << e.offset << ',' << unsigned(e.type)
                  << ',' << unsigned(e.method) << ',' << unsigned(e.usage)
                  << ',' << unsigned(e.usage_index) << ']';
        throw std::invalid_argument(message.str());
      }
      vl_it = vertex_layout_cache.emplace(vl_key, std::move(computed)).first;
    }
    const auto &layout = vl_it->second;
    for (auto binding : layout.bindings) {
      if (layout.zero_binding && binding.binding == *layout.zero_binding) {
        // Missing shader semantics are legal legacy inputs. A constant zero
        // stream preserves all shader instructions and supplies every vertex.
        if (!zero_vertex_buffer) {
          std::array<std::byte, 16> zero{};
          auto gpu = std::make_shared<GpuBuffer>();
          gpu->r = &renderer;
          gpu->id = renderer.create_buffer(16,
              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, zero);
          zero_vertex_buffer = std::move(gpu);
        }
        op.buffer_keep[op.buffer_keep_count++] = pin_buffer(zero_vertex_buffer);
        op.draw_streams[op.draw_stream_count++] =
            {zero_vertex_buffer->id, 0, binding.binding};
        continue;
      }
      if (binding.binding == 0 && up) {
        op.buffer_keep[op.buffer_keep_count++] = pin_buffer(up->vertex_buffer);
        op.draw_streams[op.draw_stream_count++] = {up->vertex_buffer->id,
                                                   up->vertex_offset, 0};
        continue;
      }
      auto &s = state.streams[binding.binding];
      auto g = gpu_buffer(buffer(s.shell));
      op.buffer_keep[op.buffer_keep_count++] = pin_buffer(g);
      op.draw_streams[op.draw_stream_count++] = {g->id, s.offset,
                                                 binding.binding};
    }
    if (indexed) {
      if (up && up->has_index) {
        op.buffer_keep[op.buffer_keep_count++] = pin_buffer(up->index_buffer);
        op.draw.index_buffer = up->index_buffer->id;
        op.draw.index_offset = up->index_offset;
        op.draw.index_type = up->index_type;
        op.draw.base_vertex = base_vertex;
      } else {
        auto b = buffer(state.index);
        auto g = gpu_buffer(b);
        op.buffer_keep[op.buffer_keep_count++] = pin_buffer(g);
        op.draw.index_buffer = g->id;
        op.draw.index_type = legacy::index_type(b->format);
        op.draw.base_vertex = base_vertex;
      }
    }
    if (rs.alpha.enabled && !op.ps->alpha_loaded) {
      op.ps->alpha = cb.shader(op.ps->raw, true);
      op.ps->alpha_rgb_policy = specialization_ids(op.ps->alpha.spirv).contains(400);
      op.ps->alpha_chain_policy = specialization_ids(op.ps->alpha.spirv).contains(401);
      op.ps->alpha_uniform_specs =
          specialization_ids(op.ps->alpha.uniform_texture_spirv);
      op.ps->alpha_usage = analyze_shader_constants(op.ps->alpha.spirv, 1);
      if (!op.ps->alpha.uniform_texture_spirv.empty())
        op.ps->alpha_usage = merge_constant_usage(
            op.ps->alpha_usage,
            analyze_shader_constants(op.ps->alpha.uniform_texture_spirv, 1));
      op.ps->alpha_loaded = true;
    }
    auto &pixel = rs.alpha.enabled ? op.ps->alpha : op.ps->normal;
    const bool point_sprite = prim.topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST &&
                              state.rs.contains(156) && state.rs.at(156) != 0;
    if (point_sprite && pixel.point_sprite_spirv.empty())
      throw std::invalid_argument("Missing point-sprite shader variant " +
                                  pixel.debug_label);
    if (cached_rs_key_gen != rs_generation) {
      cached_rs_key.clear();
      cached_rs_key.reserve(state.rs.size() * 8);
      state.rs.for_each([&](uint32_t k, uint32_t v) {
        uint32_t pair[2] = {k, v};
        cached_rs_key.append(reinterpret_cast<const char *>(pair), sizeof(pair));
      });
      cached_rs_key_gen = rs_generation;
    }
    uint32_t target_count = 0;
    for (uint32_t i = 0; i < 4; ++i)
      if (op.targets[i])
        target_count = i + 1;
    base_key_scratch.clear();
    auto append_u32 = [](std::string &out, uint32_t val) {
      out.append(reinterpret_cast<const char *>(&val), sizeof(val));
    };
    append_u32(base_key_scratch, vs_id);
    append_u32(base_key_scratch, ps_id);
    append_u32(base_key_scratch, rs.alpha.enabled ? 1u : 0u);
    append_u32(base_key_scratch, decl_id);
    append_u32(base_key_scratch, topology);
    append_u32(base_key_scratch, uint32_t(samples));
    append_u32(base_key_scratch, op.depth ? 1u : 0u);
    append_u32(base_key_scratch, target_count);
    append_u32(base_key_scratch, uint32_t(cached_rs_key.size()));
    base_key_scratch.append(cached_rs_key);
    append_u32(base_key_scratch, uint32_t(layout.bindings.size()));
    for (const auto &b : layout.bindings) {
      append_u32(base_key_scratch, b.binding);
      append_u32(base_key_scratch, b.stride);
    }
    if (auto it = base_pipeline_map.find(base_key_scratch);
        it != base_pipeline_map.end()) {
      op.base_pipeline = it->second;
    } else {
      BasePipelineSpec base;
      base.spec = rs.pipeline;
      base.spec.samples = samples;
      base.spec.topology = prim.topology;
      if (!op.depth) {
        base.spec.depth_test = false;
        base.spec.depth_write = false;
        base.spec.stencil_test = false;
      }
      base.spec.attributes = layout.attributes;
      base.spec.bindings = layout.bindings;
      base.depth_behavior = rs.depth_behavior;
      base.depth_behavior.test = base.spec.depth_test;
      base.depth_behavior.write = base.spec.depth_write;
      base.depth_behavior.fragment_discard |= pixel.discard;
      base.depth_behavior.fragment_depth_output = pixel.writes_depth;
      base.alpha_test = rs.alpha.enabled;
      base.point_sprite = point_sprite;
      op.base_pipeline = static_cast<uint32_t>(base_pipeline_storage.size());
      base_pipeline_storage.push_back(std::move(base));
      base_pipeline_map.emplace(base_key_scratch, op.base_pipeline);
    }
    for (uint32_t i = 0; i < 20; ++i) {
      uint32_t mask = i < 16 ? pixel.sampler_mask : op.vs->normal.sampler_mask;
      uint32_t slot = i < 16 ? i : i - 16;
      if (!(mask & (1u << slot)))
        continue;
      bool is_null = !state.textures[i];
      auto &shader_info = i < 16 ? pixel : op.vs->normal;
      auto dimension = shader_info.sampler_dimensions[slot];
      std::shared_ptr<Texture> tex = is_null ? nullptr : texture(state.textures[i]);
      auto g = is_null ? null_image(dimension) : gpu_texture(tex);
      if (!is_null) {
        const auto &key = tex->astc_key;
        if (!key.empty()) {
          const uint64_t role_hash =
              (uint64_t(uintptr_t(tex.get())) * 0x9e3779b97f4a7c15ull) ^
              (uint64_t(uintptr_t(&shader_info)) * 0xbf58476d1ce4e5b9ull) ^ i;
          if (astc_bindings.insert(role_hash).second)
            std::fprintf(stderr,"[MGR ASTC binding] key=%s stage=%s slot=%u srgb=%u shader=%s\n",
              key.c_str(),i<16?"PS":"VS",slot,sampler_entry(i).srgb_texture?1u:0u,shader_info.debug_label.c_str());
        }
      }
      if (is_null && null_diagnostics++ < 12)
        std::fprintf(stderr,
                     "[MGR Vulkan] NULL texture API default RGBA=0,0,0,1 "
                     "stage=%s slot=%u dimension=%u shader=%s\n",
                     i < 16 ? "PS" : "VS", slot, uint32_t(dimension),
                     shader_info.debug_label.c_str());
      op.texture_keep[op.texture_keep_count++] = pin_image(g);
      const auto &s_entry = sampler_entry(i);
      const auto &sampled_info = s_entry.info;
      TextureBinding binding{
          g->id, is_null ? null_sampler : s_entry.id,
          !is_null && s_entry.srgb_texture &&
              renderer.image(g->id).spec.srgb_format != VK_FORMAT_UNDEFINED};
      const auto &sampled_image = renderer.image(g->id).spec;
      if (i<16 && !is_null && dimension==1 && (op.ps->normal_alpha_one_slots&(1u<<slot))) {
        auto safe_address=[&](VkSamplerAddressMode mode) {
          return mode!=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
              sampled_info.borderColor==VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK ||
              sampled_info.borderColor==VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        };
        auto &candidate=op.uniform_samplers[slot];
        candidate.image=pin_image(g);
        candidate.alpha_one_eligible=safe_address(sampled_info.addressModeU) &&
                                     safe_address(sampled_info.addressModeV);
      }
      if (i < 16 && !is_null && dimension == 1 && !binding.srgb &&
          sampled_image.format == VK_FORMAT_R32_SFLOAT &&
          sampled_image.mips == 1 && sampled_image.layers == 1 &&
          sampled_image.samples == VK_SAMPLE_COUNT_1_BIT &&
          sampled_info.minFilter == VK_FILTER_NEAREST &&
          sampled_info.magFilter == VK_FILTER_NEAREST &&
          !sampled_info.anisotropyEnable) {
        if (i == 11 && op.ps->is_shadow_receiver &&
            op.ps->normal_shadow_gather_policy &&
            sampled_image.width == 1024 && sampled_image.height == 1024) {
          const float offset=state.pc.c[185][2]*state.pc.c[189][0];
          if (std::isfinite(offset) && std::abs(offset)<=1.0f/2048.0f)
            op.shadow_gather_policy=shadow_gather_policy;
        }
        auto &candidate = op.uniform_samplers[slot];
        candidate.image = pin_image(g);
        candidate.border_axes = (sampled_info.addressModeU ==
                                         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
                                     ? 1u
                                     : 0u) |
                                (sampled_info.addressModeV ==
                                         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
                                     ? 2u
                                     : 0u);
        // Native R32 sampling expands absent G/B/A after border lookup as
        // well: G/B=0,A=1, including transparent-black sampler borders.
        candidate.border = {sampled_info.borderColor ==
                                    VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                ? 1.0f
                                : 0.0f,
                            0, 0, 1};
      }
      if (profile_requested || (profiling && frames % 60 == 0)) {
        const auto &image = renderer.image(g->id).spec;
        auto setting = [&](uint32_t key, uint32_t fallback) {
          return state.sampler[i].get_or(key, fallback);
        };
        std::ostringstream description;
        description << "stage=" << (i < 16 ? "PS" : "VS") << " slot=" << slot
                    << " resource=" << g->id << " extent=" << image.width << 'x'
                    << image.height << " layers=" << image.layers
                    << " mips=" << image.mips << " vkformat=" << image.format
                    << " null=" << is_null << " srgb=" << binding.srgb
                    << " mag=" << setting(5, 1) << " min=" << setting(6, 1)
                    << " mip=" << setting(7, 0)
                    << " anisotropy=" << (!is_null && setting(6, 1) == 3)
                    << " maxAniso=" << setting(10, 1)
                    << " lodBias=" << real(setting(8, 0))
                    << " maxMip=" << setting(9, 0)
                    << " address=" << setting(1, 1) << ',' << setting(2, 1)
                    << ',' << setting(3, 1);
        op.texture_diagnostics.push_back(description.str());
      }
      if (i < 16)
        op.draw.fragment_textures[i] = binding;
      else
        op.draw.vertex_textures[i - 16] = binding;
    }
    if (!op.vs->normal.ubo_override_spirv.empty())
      for (const auto &definition : op.vs->normal.float_defs)
        if (definition.index >= state.vc.c.size())
          throw std::invalid_argument(
              "DEF overlay register exceeds float bank");
    if (op.ps->is_shadow_receiver) {
      bool zero = true;
      for (uint32_t index : {10u, 11u, 28u, 29u, 31u, 34u})
        for (float value : state.pc.c[index])
          zero &= bits(value) == 0;
      op.shadow_zero_cascade = zero;
      op.shadow_unit_bounds = zero && bits(state.pc.c[184][1]) == 0 &&
                              bits(state.pc.c[184][2]) == 0x3f800000;
    }
    op.draw.count = prim.element_count;
    op.draw.first = start;
    op.draw.viewport = {float(state.viewport.x),
                        float(state.viewport.y + state.viewport.height),
                        float(state.viewport.width),
                        -float(state.viewport.height),
                        state.viewport.min_z,
                        state.viewport.max_z};
    // Disabling D3D9 scissor must cover the current render target, which can
    // be taller than the swapchain (e.g. 1024-square shadow maps at 720p).
    // Keep the API scissor rectangle untouched for a later enabled draw.
    const auto raster_extent = desc(op.targets[0]);
    op.draw.scissor =
        rs.scissor ? VkRect2D{{state.scissor.left, state.scissor.top},
                              {uint32_t(std::max(0, state.scissor.right -
                                                        state.scissor.left)),
                               uint32_t(std::max(0, state.scissor.bottom -
                                                        state.scissor.top))}}
                   : VkRect2D{{0, 0}, {raster_extent.width, raster_extent.height}};
    // Vulkan negative viewport preserves D3D clip-space Y. D3D9 half-pixel
    // input centers are shifted once in clip space; all arithmetic remains
    // FP32.
    op.draw.correction = {1.0f / state.viewport.width,
                          -1.0f / state.viewport.height,
                          1,
                          0,
                          -.5f,
                          -.5f,
                          0,
                          0};
    op.draw.blend_constants = rs.blend_constants;
    op.draw.stencil_reference = rs.stencil_reference;
    // Infer a discarded color load from actual geometry and shader dataflow,
    // never from a shader name or its viewport/bounding box alone.
    const auto &proof_pipeline = base_pipeline_storage[op.base_pipeline];
    if (!indexed && prim.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP &&
        op.draw.count == 4 && op.draw.instances == 1 && !op.active_query &&
        !op.depth && !rs.alpha.enabled && pixel.color0_output &&
        !pixel.discard && !pixel.writes_depth &&
        samples == VK_SAMPLE_COUNT_1_BIT &&
        proof_pipeline.spec.cull == VK_CULL_MODE_NONE &&
        proof_pipeline.spec.polygon_mode == VK_POLYGON_MODE_FILL &&
        !proof_pipeline.spec.alpha_to_coverage &&
        proof_pipeline.spec.blend.size() == 1 &&
        !proof_pipeline.spec.blend[0].blendEnable &&
        proof_pipeline.spec.blend[0].colorWriteMask == 15 &&
        (!state.rs.contains(152) || !state.rs.at(152)) &&
        (!state.rs.contains(162) || (state.rs.at(162) & 1)) &&
        !op.targets[1] && !op.targets[2] && !op.targets[3] &&
        std::none_of(op.texture_keep.begin(),
                     op.texture_keep.begin() + op.texture_keep_count,
                     [&](const auto &image) {
                       return image->id == op.targets[0]->texture->gpu->id;
                     })) {
      auto extent = desc(op.targets[0]);
      if (op.draw.scissor.offset.x <= 0 && op.draw.scissor.offset.y <= 0 &&
          int64_t(op.draw.scissor.offset.x) + op.draw.scissor.extent.width >= extent.width &&
          int64_t(op.draw.scissor.offset.y) + op.draw.scissor.extent.height >= extent.height) {
        auto input = std::find_if(op.vs->normal.inputs.begin(), op.vs->normal.inputs.end(),
            [](const auto &in) { return in.usage == 0 && in.usage_index == 0; });
        auto element = std::find_if(decl->elements.begin(), decl->elements.end(),
            [](const auto &e) { return e.stream < 16 && e.usage == 0 && e.usage_index == 0; });
        if (input != op.vs->normal.inputs.end() && element != decl->elements.end() &&
            !element->method && (element->type == 2 || element->type == 3)) {
          FullscreenOverwriteInput proof;
          proof.vertex_shader = op.vs->raw;
          proof.position_input = input->location;
          proof.constants = state.vc.c;
          std::copy_n(op.draw.correction.begin(), 4, proof.correction.begin());
          proof.viewport = {op.draw.viewport.x, op.draw.viewport.y,
                            op.draw.viewport.width, op.draw.viewport.height};
          proof.width = extent.width; proof.height = extent.height;
          proof.subpixel_precision_bits = d.caps.properties.limits.subPixelPrecisionBits;
          std::span<const std::byte> bytes;
          uint64_t offset = element->offset;
          uint32_t stride = 0;
          if (up && element->stream == 0) {
            bytes = up->vertex_data; stride = up->vertex_stride;
          } else if (!up) {
            const auto &stream = state.streams[element->stream];
            if (stream.shell) {
              auto source = buffer(stream.shell);
              bytes = {ptr<const std::byte>(source->low), source->size};
              stride = stream.stride; offset += stream.offset;
            }
          }
          const uint32_t size = element->type == 2 ? 12 : 16;
          bool valid = stride >= size;
          for (uint32_t vertex = 0; valid && vertex < 4; ++vertex) {
            const uint64_t at = offset + (uint64_t(start) + vertex) * stride;
            valid = at <= bytes.size() && size <= bytes.size() - at;
            if (valid) {
              proof.positions[vertex] = {0, 0, 0, 1};
              std::memcpy(proof.positions[vertex].data(), bytes.data() + at, size);
            }
          }
          if (valid)
            op.full_color_overwrite = prove_fullscreen_strip(proof).covers;
        }
      }
    }
    // Bounded, opt-in CPU-side evidence for the actual expensive logo draws.
    // No GPU readback, state changes or assumptions about finite coordinates.
    if ((profiling || profile_requested) && shadow_snapshots < 4 &&
        std::getenv("MGR_NATIVE_SHADOW_SNAPSHOT") && op.ps->is_shadow_receiver) {
      uint32_t snapshot = shadow_snapshots++;
      std::fprintf(stderr,
                   "[MGR SHADOW SNAPSHOT] id=%u frame=%llu indexed=%u first=%u "
                   "count=%u base=%d VS=%s PS=%s\n",
                   snapshot, static_cast<unsigned long long>(frames), indexed,
                   start, op.draw.count, base_vertex,
                   op.vs->normal.debug_label.c_str(),
                   op.ps->normal.debug_label.c_str());
      auto constants = [&](const char *stage, const ShaderConstants &values,
                           std::initializer_list<uint32_t> indices) {
        for (uint32_t index : indices) {
          const auto &v = values.c[index];
          std::fprintf(stderr,
                       "[MGR SHADOW CONSTANT] id=%u stage=%s c=%u "
                       "bits=%08x,%08x,%08x,%08x\n",
                       snapshot, stage, index, bits(v[0]), bits(v[1]),
                       bits(v[2]), bits(v[3]));
        }
      };
      constants("VS", state.vc, {4, 5, 24, 25, 26, 27});
      constants(
          "PS", state.pc,
          {10, 11, 12, 13, 14, 15, 28, 29, 30, 31, 34, 184, 185, 189, 193});
      for (const auto &element : decl->elements)
        std::fprintf(stderr,
                     "[MGR SHADOW DECL] id=%u stream=%u offset=%u type=%u "
                     "usage=%u usage_index=%u\n",
                     snapshot, element.stream, element.offset, element.type,
                     element.usage, element.usage_index);
      if (!indexed && op.draw.count <= 8) {
        for (const auto &binding : layout.bindings) {
          const auto &stream = state.streams[binding.binding];
          auto source = buffer(stream.shell);
          uint64_t begin =
              uint64_t(stream.offset) + uint64_t(start) * stream.stride;
          uint64_t length = uint64_t(op.draw.count) * stream.stride;
          if (begin <= source->size && length <= source->size - begin &&
              length <= 2048) {
            std::fprintf(
                stderr, "[MGR SHADOW STREAM] id=%u binding=%u stride=%u bytes=",
                snapshot, binding.binding, stream.stride);
            auto bytes = ptr<const unsigned char>(source->low);
            for (uint64_t n = begin; n < begin + length; ++n)
              std::fprintf(stderr, "%02x", unsigned(bytes[n]));
            std::fputc('\n', stderr);
          }
        }
      }
    }
    const auto &vs_usage = op.vs->normal_usage;
    const auto &ps_usage =
        rs.alpha.enabled ? op.ps->alpha_usage : op.ps->normal_usage;
    std::optional<ShadowProjectionRows> projection_rows;
    if (!rs.alpha.enabled && op.ps->is_shadow_receiver &&
        op.ps->normal_shadow_projection_policy && op.shadow_clip_policy==2u) {
      if (!op.vs->normal_shadow_projection_policy)
        throw std::invalid_argument("Shadow projection fragment requires its vertex variant");
      projection_rows=compose_shadow_projection(state.pc);
      if (!projection_rows) op.shadow_clip_policy=1u;
    }
    auto override_projection = [&](size_t cursor, size_t offset, size_t size) {
      if (!projection_rows) return;
      constexpr size_t first=shadow_projection_register_base*16;
      constexpr size_t last=first+sizeof(ShadowProjectionRows);
      const size_t begin=std::max(offset,first), end=std::min(offset+size,last);
      if (begin<end)
        std::memcpy(const_arena.data()+cursor+begin-offset,
                    reinterpret_cast<const std::byte *>(&*projection_rows)+begin-first,
                    end-begin);
    };
    op.vc_offset = static_cast<uint32_t>(const_arena.size());
    op.vc_size = vs_usage.total_bytes;
    if (op.vc_size) {
      const_arena.resize(op.vc_offset + op.vc_size);
      const auto *src = reinterpret_cast<const std::byte *>(&state.vc);
      size_t cursor = op.vc_offset;
      for (const auto &s : vs_usage.spans) {
        std::memcpy(const_arena.data() + cursor, src + s.offset, s.size);
        override_projection(cursor, s.offset, s.size);
        cursor += s.size;
      }
    }
    op.pc_offset = static_cast<uint32_t>(const_arena.size());
    op.pc_size = ps_usage.total_bytes;
    if (op.pc_size) {
      const_arena.resize(op.pc_offset + op.pc_size);
      const auto *src = reinterpret_cast<const std::byte *>(&state.pc);
      size_t cursor = op.pc_offset;
      for (const auto &s : ps_usage.spans) {
        std::memcpy(const_arena.data() + cursor, src + s.offset, s.size);
        override_projection(cursor, s.offset, s.size);
        cursor += s.size;
      }
    }
    if (!draws) {
      auto target = op.targets[0] ? desc(op.targets[0]) : desc(op.depth);
      std::fprintf(stderr,
                   "[MGR Vulkan] first draw viewport=%u,%u %ux%u "
                   "depth=%g..%g RT=%ux%u topology=%u elements=%u\n",
                   state.viewport.x, state.viewport.y, state.viewport.width,
                   state.viewport.height, double(state.viewport.min_z),
                   double(state.viewport.max_z), target.width, target.height,
                   topology, op.draw.count);
    }
    rollback.active = false;
    ++draws;
  }
void NativeGameRenderer::Impl::enqueue_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil,
                     uint32_t count, uint32_t rects) {
    auto compatible =
        [&](const std::shared_ptr<Surface> &depth,
            const std::array<std::shared_ptr<Surface>, 4> &colors) {
          if (!depth || !colors[0])
            return false;
          auto ds = desc(depth), cs = desc(colors[0]);
          bool msrtss = d.caps.multisampled_to_single &&
                        depth->texture->samples != VK_SAMPLE_COUNT_1_BIT;
          for (const auto &target : colors) {
            if (!target)
              continue;
            auto extent = desc(target);
            if (extent.width != cs.width || extent.height != cs.height ||
                ds.width < extent.width || ds.height < extent.height)
              return false;
            if (target->texture->samples != depth->texture->samples) {
              if (!msrtss)
                return false;
              // A mixed pass requires every color image to opt into MSRTSS.
              for (const auto &color_target : colors)
                if (color_target &&
                    (color_target->texture->samples != VK_SAMPLE_COUNT_1_BIT ||
                     !renderer.image(gpu_texture(color_target->texture)->id)
                          .spec.multisampled_to_single))
                  return false;
            }
          }
          return true;
        };
    // D3D9 may keep an inactive MSAA depth binding while drawing/clearing a
    // single-sample color target. Keep a supported MSRTSS clear together so
    // the following depth draw can retain the same pass and LRZ initialization.
    // Truly incompatible bindings still require independent real GPU clears.
    if ((flags & 1) && (flags & 6) && state.targets[0] && state.depth) {
      auto depth_target = surface(state.depth);
      std::array<std::shared_ptr<Surface>, 4> colors{};
      for (size_t i = 0; i < colors.size(); ++i)
        if (state.targets[i])
          colors[i] = surface(state.targets[i]);
      bool legacy_mismatch =
          !merge_clears &&
          std::any_of(colors.begin(), colors.end(), [&](const auto &target) {
            return target &&
                   target->texture->samples != depth_target->texture->samples;
          });
      if (legacy_mismatch || !compatible(depth_target, colors)) {
        enqueue_clear(flags & 1, color, z, stencil, count, rects);
        enqueue_clear(flags & 6, color, z, stencil, count, rects);
        return;
      }
    }
    FrameOp op;
    op.kind = FrameOp::ClearKind;
    if (flags & 1)
      for (uint32_t i = 0; i < 4; ++i)
        if (state.targets[i]) {
          op.targets[i] = surface(state.targets[i]);
          gpu_texture(op.targets[i]->texture);
        }
    if ((flags & 6) && state.depth) {
      op.depth = surface(state.depth);
      gpu_texture(op.depth->texture);
    }
    if (!op.targets[0] && !op.depth)
      return;
    op.clear_flags = flags;
    op.color = color;
    op.clear_z = z;
    op.stencil = stencil;
    if (count) {
      if (count > 4096)
        throw std::invalid_argument("Clear rectangle count");
      op.rects.assign(ptr<Rect>(rects), ptr<Rect>(rects) + count);
    } else {
      auto extent = op.targets[0] ? desc(op.targets[0]) : desc(op.depth);
      uint32_t right =
          std::min(extent.width, state.viewport.x + state.viewport.width);
      uint32_t bottom =
          std::min(extent.height, state.viewport.y + state.viewport.height);
      if (right <= state.viewport.x || bottom <= state.viewport.y)
        return;
      op.rects.push_back({int32_t(state.viewport.x), int32_t(state.viewport.y),
                          int32_t(right), int32_t(bottom)});
    }
    // Consecutive full clears have no intervening consumer. Fold a
    // repeated depth/stencil clear into the same earlier clear snapshot while
    // retaining all its color attachments and final values for each aspect.
    if (!frame.empty() && op.depth && !op.targets[0]) {
      auto &previous = frame.back();
      auto full = [&](const FrameOp &clear, const SurfaceDesc &extent) {
        return clear.rects.size() == 1 && clear.rects[0].left == 0 &&
               clear.rects[0].top == 0 &&
               clear.rects[0].right == int32_t(extent.width) &&
               clear.rects[0].bottom == int32_t(extent.height);
      };
      auto extent = desc(op.depth);
      bool same_rect = previous.rects.size() == op.rects.size() &&
                       !std::memcmp(previous.rects.data(), op.rects.data(),
                                    op.rects.size() * sizeof(Rect));
      bool same_colors =
          previous.targets[0] && !(state.rs.contains(194) && state.rs.at(194));
      for (size_t i = 0; i < previous.targets.size(); ++i) {
        auto current = state.targets[i] ? surface(state.targets[i]) : nullptr;
        same_colors &= previous.targets[i] == current;
        if (current)
          same_colors &= !current->level && !current->face;
      }
      // Join adjacent full color and depth clears only for the exact current
      // attachment set. Partial/larger-depth clears keep their original area.
      if (merge_clears && previous.kind == FrameOp::ClearKind &&
          previous.clear_flags == 1 && !previous.depth && same_colors &&
          !previous.srgb_write && !op.depth->level && !op.depth->face &&
          same_rect && full(previous, desc(previous.targets[0])) &&
          full(op, extent) && compatible(op.depth, previous.targets))
        previous.depth = op.depth;
      if (previous.kind == FrameOp::ClearKind && previous.depth == op.depth &&
          (!previous.targets[0] || (same_colors && !previous.srgb_write &&
                                    compatible(op.depth, previous.targets))) &&
          full(previous, extent) && full(op, extent) && same_rect) {
        previous.clear_flags |= op.clear_flags;
        if (op.clear_flags & 2)
          previous.clear_z = op.clear_z;
        if (op.clear_flags & 4)
          previous.stencil = op.stencil;
        return;
      }
    }
    frame.push_back(std::move(op));
  }
std::optional<size_t>
NativeGameRenderer::Impl::overwritten_before_use(const std::shared_ptr<Surface> &surface,
                         VkImageAspectFlagBits aspect, size_t next) {
    auto image = surface->texture->gpu->id;
    bool can_sample =
        bool(renderer.image(image).spec.usage & VK_IMAGE_USAGE_SAMPLED_BIT);
    for (; next < frame.size(); ++next) {
      const auto &op = frame[next];
      // Query boundaries remain conservative ordering/observation barriers.
      if (op.kind == FrameOp::QueryBeginKind ||
          op.kind == FrameOp::QueryEndKind ||
          op.kind == FrameOp::EventEndKind)
        return std::nullopt;
      if ((op.copy_source && op.copy_source->id == image) ||
          (op.copy_destination && op.copy_destination->id == image))
        return std::nullopt;
      if (can_sample)
        for (uint8_t k = 0; k < op.texture_keep_count; ++k)
          if (op.texture_keep[k]->id == image)
            return std::nullopt;
      bool attached = op.depth && op.depth->texture->gpu->id == image;
      for (const auto &target : op.targets)
        attached |= target && target->texture->gpu->id == image;
      if (!attached)
        continue;
      if (op.kind != FrameOp::ClearKind)
        return std::nullopt;
      uint32_t flag = aspect == VK_IMAGE_ASPECT_COLOR_BIT   ? 1
                      : aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? 2
                                                            : 4;
      if (!(op.clear_flags & flag))
        continue; // Clearing another aspect does not consume this one.
      const auto &texture = *surface->texture;
      // A logical framebuffer smaller than physical depth does not overwrite
      // the untouched pixels: require the entire actual subresource extent.
      if (surface->level || surface->face || op.rects.size() != 1)
        return std::nullopt;
      const auto &rect = op.rects[0];
      if (rect.left == 0 && rect.top == 0 &&
          rect.right == int32_t(texture.width) &&
          rect.bottom == int32_t(texture.height))
        return next;
      return std::nullopt;
    }
    return std::nullopt; // Unknown users beyond this queued batch require
                         // STORE.
  }

} // namespace mgr::vulkan
