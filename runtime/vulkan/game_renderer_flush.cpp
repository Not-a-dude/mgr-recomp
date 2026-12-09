#include "game_renderer_impl.h"

namespace mgr::vulkan {
void NativeGameRenderer::Impl::flush(ResourceId present_target, const char *reason) {
    if (fatal_flush)
      throw std::runtime_error("Native renderer is lost after failed flush");
    try {
      flush_recorded(present_target, reason);
    } catch (const std::exception &e) {
      fatal_flush = true;
      // Preserve the exact queued operations and query ownership for diagnosis.
      // Retrying would replay a broken frame and overwrite its query pools.
      std::fprintf(stderr,
                   "[MGR Vulkan FATAL] flush failed; queued_ops=%zu "
                   "draws=%llu presents=%llu; no retry/reset: %s\n",
                   frame.size(), static_cast<unsigned long long>(draws),
                   static_cast<unsigned long long>(frames), e.what());
      throw;
    }
  }
void NativeGameRenderer::Impl::flush_recorded(ResourceId present_target, const char *reason) {
    if (frame.empty())
      return;
    if (active_occlusion)
      throw std::invalid_argument(
          "Cannot flush while an occlusion query is active");
    const auto flush_started = std::chrono::steady_clock::now();
    const bool time_cpu = cpu_phases && frames % 120 == 0;
    timespec cpu_started{}, cpu_record_started{}, cpu_recorded{};
    bool cpu_clock_valid =
        time_cpu && clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_started) == 0;
    const bool profile = profile_requested || (profiling && frames % 60 == 0);
    const size_t deferred_ids = renderer.deferred_destruction_count();
    const char *overlap_control = std::getenv("MGR_NATIVE_RECORD_OVERLAP");
    // Keep one GPU submission in flight, but build the next command buffer
    // before waiting for it. Any resource churn forces an ordinary retirement
    // so deferred table IDs cannot accumulate over uninterrupted async frames.
    const bool maintenance_retire = deferred_ids != 0;
    const bool record_overlap =
        pipeline_frames && !profile && !maintenance_retire &&
        !(overlap_control && !std::strcmp(overlap_control, "0"));
    if (!record_overlap)
      retire();
    resolve_deferred_shadow_stencil();
    if (fused_shadows_enabled)
      fuse_shadow_receivers();
    const auto retired = std::chrono::steady_clock::now();
    gather_softpt_quads(profile);
    uint32_t batched_quad_draws = 0, quad_batches = 0;
    if (batch_quads) {
      auto is_quad = [&](const FrameOp &op) {
        return op.kind == FrameOp::DrawKind && !op.active_query &&
               !op.draw.index_buffer && op.draw.count == 4 &&
               op.draw.instances == 1 && !op.draw.first &&
               !op.draw.first_instance && !op.draw.base_vertex &&
               op.draw_stream_count == 1 &&
               base_pipeline_storage[op.base_pipeline].spec.topology ==
                   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
      };
      auto same_constants = [&](uint32_t first, uint32_t size,
                                uint32_t next, uint32_t next_size) {
        return size == next_size &&
               (!size || !std::memcmp(const_arena.data() + first,
                                     const_arena.data() + next, size));
      };
      size_t kept = 0;
      for (size_t i = 0; i < frame.size();) {
        auto &first = frame[i];
        size_t end = i + 1;
        if (is_quad(first)) {
          const auto &spec = base_pipeline_storage[first.base_pipeline].spec;
          while (spec.bindings.size() == 1 &&
                 spec.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX &&
                 end < frame.size()) {
            const auto &next = frame[end];
            if (!is_quad(next) || next.base_pipeline != first.base_pipeline ||
                next.targets != first.targets || next.depth != first.depth ||
                next.srgb_write != first.srgb_write ||
                next.draw.vertex_textures != first.draw.vertex_textures ||
                next.draw.fragment_textures != first.draw.fragment_textures ||
                next.draw_streams[0].buffer != first.draw_streams[0].buffer ||
                next.draw_streams[0].binding != first.draw_streams[0].binding ||
                next.draw_streams[0].offset != first.draw_streams[0].offset +
                    (end - i) * 4 * spec.bindings[0].stride ||
                std::memcmp(&next.draw.viewport, &first.draw.viewport,
                            sizeof(VkViewport)) ||
                std::memcmp(&next.draw.scissor, &first.draw.scissor,
                            sizeof(VkRect2D)) ||
                next.draw.stencil_reference != first.draw.stencil_reference ||
                std::memcmp(next.draw.correction.data(), first.draw.correction.data(),
                            sizeof(first.draw.correction)) ||
                std::memcmp(next.draw.blend_constants.data(),
                            first.draw.blend_constants.data(),
                            sizeof(first.draw.blend_constants)) ||
                !same_constants(first.vc_offset, first.vc_size,
                                next.vc_offset, next.vc_size) ||
                !same_constants(first.pc_offset, first.pc_size,
                                next.pc_offset, next.pc_size))
              break;
            ++end;
          }
          if (end > i + 1) {
            uint32_t quads = uint32_t(end - i);
            std::vector<uint32_t> indices(quads * 5 - 1);
            for (uint32_t q = 0; q < quads; ++q) {
              for (uint32_t v = 0; v < 4; ++v)
                indices[q * 5 + v] = q * 4 + v;
              if (q + 1 < quads)
                indices[q * 5 + 4] = UINT32_MAX;
            }
            auto index = alloc_up(indices.data(), uint32_t(indices.size() * 4));
            auto found = restart_pipelines.find(first.base_pipeline);
            if (found == restart_pipelines.end()) {
              auto variant = base_pipeline_storage[first.base_pipeline];
              variant.spec.primitive_restart = true;
              auto id = uint32_t(base_pipeline_storage.size());
              base_pipeline_storage.push_back(std::move(variant));
              found = restart_pipelines.emplace(first.base_pipeline, id).first;
            }
            first.base_pipeline = found->second;
            first.draw.index_buffer = index.buffer->id;
            first.draw.index_offset = index.offset;
            first.draw.index_type = VK_INDEX_TYPE_UINT32;
            first.draw.count = uint32_t(indices.size());
            first.buffer_keep[first.buffer_keep_count++] = pin_buffer(index.buffer);
            batched_quad_draws += quads;
            ++quad_batches;
          }
        }
        if (kept != i)
          frame[kept] = std::move(first);
        ++kept;
        i = end;
      }
      frame.resize(kept);
    }
    if ((profile_requested || (profiling && frames % 60 == 0)) ||
        (batched_quad_draws && quad_diagnostics++ < 12))
      std::fprintf(stderr,
          "[MGR Vulkan QUADS] frame=%llu original_draws=%u batches=%u\n",
          static_cast<unsigned long long>(frames), batched_quad_draws, quad_batches);
    // Plan against pinned actual allocation versions before uploads, layouts or
    // provenance updates. Mutable texture handles alone cannot prove liveness.
    bool has_copy = dead_copies_enabled && std::any_of(frame.begin(), frame.end(), [](const auto &op) {
      return op.kind == FrameOp::CopyKind;
    });
    std::vector<GpuImage *> copy_plan_keep;
    std::vector<RecordedCopyAccess> copy_access(has_copy ? frame.size() : 0);
    bool copy_plan_stable = true;
    std::unordered_map<ResourceId, std::pair<VkImage, VkDeviceMemory>>
        copy_allocations;
    std::unordered_set<VkImage> seen_images;
    std::unordered_set<VkDeviceMemory> seen_memories;
    auto pin_copy_image = [&](const auto &image) {
      if (!image) {
        copy_plan_stable = false;
        return ResourceId{};
      }
      if (copy_allocations.contains(image->id))
        return image->id;
      const auto &native = renderer.image(image->id);
      auto allocation = std::pair{native.handle, native.memory};
      if (!native.handle || !native.memory ||
          seen_images.contains(native.handle) ||
          seen_memories.contains(native.memory))
        copy_plan_stable = false;
      seen_images.insert(native.handle);
      seen_memories.insert(native.memory);
      copy_allocations.emplace(image->id, allocation);
      if constexpr (requires { image.get(); }) pin_image(image);
      copy_plan_keep.push_back(resource_pointer(image));
      return image->id;
    };
    auto pin_copy_surface = [&](const std::shared_ptr<Surface> &surface) {
      if (!surface || !surface->texture || surface->texture->dirty ||
          !surface->texture->gpu) {
        copy_plan_stable = false;
        return ResourceId{};
      }
      return pin_copy_image(surface->texture->gpu);
    };
    auto full_copy_surface = [&](const std::shared_ptr<Surface> &surface,
                                 const Rect &rect) {
      const auto &spec = renderer.image(surface->texture->gpu->id).spec;
      return surface->level == 0 && surface->face == 0 && spec.mips == 1 &&
             spec.layers == 1 && spec.aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
             rect.left == 0 && rect.top == 0 &&
             rect.right == int32_t(spec.width) &&
             rect.bottom == int32_t(spec.height);
    };
    for (size_t i = 0; i < copy_access.size(); ++i) {
      const auto &op = frame[i];
      auto &access = copy_access[i];
      if (op.kind == FrameOp::QueryBeginKind ||
          op.kind == FrameOp::QueryEndKind ||
          op.kind == FrameOp::EventEndKind ||
          op.kind == FrameOp::ReadbackKind) {
        access.kind = RecordedCopyAccess::Kind::Query;
        continue;
      }
      access.accesses_complete = true;
      if (op.kind == FrameOp::CopyKind) {
        access.kind = RecordedCopyAccess::Kind::Copy;
        access.source = pin_copy_image(op.copy_source);
        access.destination = pin_copy_image(op.copy_destination);
        if (!access.source || !access.destination)
          continue;
        const auto &source = renderer.image(access.source);
        const auto &destination = renderer.image(access.destination);
        bool full = full_copy_surface(op.source, op.source_rect) &&
                    full_copy_surface(op.destination, op.destination_rect) &&
                    source.spec.width == destination.spec.width &&
                    source.spec.height == destination.spec.height;
        access.destination_full_physical_image = full;
        access.destination_mip = op.destination->level;
        access.destination_layer = op.destination->face;
        access.destination_mip_count = access.destination_layer_count = 1;
        access.compatible_color_copy =
            full && source.spec.format == destination.spec.format &&
            destination.spec.samples == VK_SAMPLE_COUNT_1_BIT &&
            op.filter <= 2;
        // Backend images each own a separate vkAllocateMemory allocation.
        // Verify that concrete allocation identity, including retained versions.
        access.resources_proven_non_aliasing =
            source.handle != destination.handle &&
            source.memory != destination.memory;
        access.copy_has_other_effects = false;
      } else if (op.kind == FrameOp::DrawKind ||
                 op.kind == FrameOp::ClearKind) {
        access.kind = RecordedCopyAccess::Kind::Access;
        auto attachment = [&](const std::shared_ptr<Surface> &surface) {
          if (!surface)
            return;
          auto id = pin_copy_surface(surface);
          access.reads.push_back(id);
          access.writes.push_back(id);
        };
        for (const auto &target : op.targets)
          attachment(target);
        attachment(op.depth);
        for (uint8_t k = 0; k < op.texture_keep_count; ++k)
          access.reads.push_back(pin_copy_image(op.texture_keep[k]));
      } else {
        access.accesses_complete = false;
      }
    }
    size_t dead_copies = 0;
    if (has_copy && copy_plan_stable) {
      auto dead = plan_dead_color_copies(copy_access);
      dead_copies = dead.size();
      if (!dead.empty()) {
        std::vector<FrameOp> retained;
        retained.reserve(frame.size() - dead.size());
        size_t next_dead = 0;
        for (size_t i = 0; i < frame.size(); ++i)
          if (next_dead < dead.size() && dead[next_dead] == i)
            ++next_dead;
          else
            retained.push_back(std::move(frame[i]));
        frame.swap(retained);
      }
    }
    if ((profiling || profile_requested) && dead_copies)
      std::fprintf(stderr,
                   "[MGR Vulkan PROFILE COPY] frame=%llu dead_full_copies=%zu\n",
                   static_cast<unsigned long long>(frames), dead_copies);
    // MSRTSS is useful when the clear initializes a real depth draw in the
    // same pass. A clear-only mixed-sample pass instead forces GMEM on older
    // Adreno hardware. Split only those segments before allocating query pools
    // or recording commands; preserve every clear rectangle and query boundary.
    std::vector<size_t> split_clears;
    for (size_t i = 0; i < frame.size(); ++i) {
      const auto &op = frame[i];
      if (op.kind != FrameOp::ClearKind || !(op.clear_flags & 1) ||
          !(op.clear_flags & 6) || !op.targets[0] || !op.depth ||
          op.targets[0]->texture->samples != VK_SAMPLE_COUNT_1_BIT ||
          op.depth->texture->samples == VK_SAMPLE_COUNT_1_BIT)
        continue;
      auto key = targets_key(op);
      bool has_draw = false;
      for (size_t next = i + 1; next < frame.size(); ++next) {
        const auto &candidate = frame[next];
        if (candidate.kind == FrameOp::QueryBeginKind ||
            candidate.kind == FrameOp::QueryEndKind ||
            candidate.kind == FrameOp::EventEndKind)
          continue;
        if (candidate.kind == FrameOp::CopyKind ||
            targets_key(candidate) != key)
          break;
        if (candidate.kind == FrameOp::DrawKind) {
          has_draw = true;
          break;
        }
      }
      if (!has_draw)
        split_clears.push_back(i);
    }
    if (!split_clears.empty()) {
      std::vector<std::array<FrameOp, 2>> replacements;
      replacements.reserve(split_clears.size());
      for (size_t i : split_clears) {
        std::array<FrameOp, 2> pair{frame[i], frame[i]};
        pair[0].clear_flags &= 1;
        pair[0].depth.reset();
        pair[1].clear_flags &= 6;
        pair[1].targets = {};
        replacements.push_back(std::move(pair));
      }
      std::vector<FrameOp> prepared;
      prepared.reserve(frame.size() + split_clears.size());
      size_t split = 0;
      for (size_t i = 0; i < frame.size(); ++i) {
        if (split < split_clears.size() && split_clears[split] == i) {
          prepared.push_back(std::move(replacements[split][0]));
          prepared.push_back(std::move(replacements[split][1]));
          ++split;
        } else {
          prepared.push_back(std::move(frame[i]));
        }
      }
      frame.swap(prepared);
    }
    // A full clear may precede unrelated shadow-map work. Delay it only until
    // the first observer of ANY of its exact allocations, and only when that
    // observer uses the identical framebuffer. It then becomes loadOp CLEAR
    // in the consumer pass, avoiding a clear-only store followed by a reload.
    // Query/event/readback markers are hard boundaries for this scheduling.
    uint32_t delayed_clears = 0;
    for (size_t at = 0; at < frame.size(); ++at) {
      const auto &clear = frame[at];
      if (clear.kind != FrameOp::ClearKind || clear.active_query ||
          clear.rects.size() != 1 || clear.rects[0].left ||
          clear.rects[0].top)
        continue;
      std::set<ResourceId> cleared_images;
      auto full = [&](const std::shared_ptr<Surface> &surface) {
        if (!surface)
          return true;
        const auto &image = renderer.image(surface->texture->gpu->id);
        cleared_images.insert(surface->texture->gpu->id);
        return !surface->level && !surface->face && image.spec.mips == 1 &&
               image.spec.layers == 1 &&
               clear.rects[0].right == int32_t(image.spec.width) &&
               clear.rects[0].bottom == int32_t(image.spec.height);
      };
      bool eligible = full(clear.depth);
      for (const auto &target : clear.targets)
        eligible &= full(target);
      if (!eligible || cleared_images.empty())
        continue;
      for (size_t next = at + 1; next < frame.size(); ++next) {
        const auto &candidate = frame[next];
        if (candidate.kind != FrameOp::DrawKind &&
            candidate.kind != FrameOp::ClearKind &&
            candidate.kind != FrameOp::CopyKind)
          break;
        bool observed = false;
        auto observes = [&](const auto &image) {
          return image && cleared_images.contains(image->id);
        };
        observed |= observes(candidate.copy_source) ||
                    observes(candidate.copy_destination);
        if (candidate.depth)
          observed |= observes(candidate.depth->texture->gpu);
        for (const auto &target : candidate.targets)
          if (target)
            observed |= observes(target->texture->gpu);
        for (uint8_t k = 0; k < candidate.texture_keep_count; ++k)
          observed |= observes(candidate.texture_keep[k]);
        if (!observed)
          continue;
        if (next > at + 1 && candidate.kind == FrameOp::DrawKind &&
            targets_key(candidate) == targets_key(clear)) {
          std::rotate(frame.begin() + at, frame.begin() + at + 1,
                      frame.begin() + next);
          ++delayed_clears;
          // Visit the newly shifted independent operation next.
          if (at)
            --at;
        }
        break;
      }
    }
    if (profile && delayed_clears)
      std::fprintf(stderr,
          "[MGR Vulkan PROFILE CLEAR] delayed_into_consumer=%u\n",
          delayed_clears);
    auto record_start = std::chrono::steady_clock::now();
    if (cpu_clock_valid)
      cpu_clock_valid =
          clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_record_started) == 0;
    // Detailed evidence must describe the real 3D scene, not the small logo
    // batches that happen to render while the game initializes.
    bool detail = profile && frame.size() >= 100 && !profile_detail_dumped;
    if (detail)
      profile_detail_dumped = true;
    uint32_t pass_index = 0, current_pass = 0;
    std::shared_ptr<QueryVersion> timestamps;
    if (profile) {
      if (d.caps.timestamp_valid_bits) {
        timestamps = std::make_shared<QueryVersion>();
        timestamps->device = &d;
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = uint32_t(frame.size() * 2 + 3);
        check(d.vk.CreateQueryPool(d.handle, &info, nullptr, &timestamps->pool),
              "vkCreateQueryPool(profile timestamps)");
      }
    }
    const bool qcom_snapshot_supported = std::find(d.caps.extensions.begin(),
        d.caps.extensions.end(), VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME) !=
        d.caps.extensions.end();
    // Allocate before recording. Transient scratch is kept by this renderer;
    // consecutive passes/frames access it in submission order with barriers.
    if (fuse_snapshots && fuse_snapshot_tail && snapshot_shader_resolve &&
        qcom_snapshot_supported) {
      for (const auto &candidate : frame) {
        if (candidate.kind != FrameOp::CopyKind)
          continue;
        const auto &spec = renderer.image(candidate.copy_source->id).spec;
        if (spec.samples != VK_SAMPLE_COUNT_1_BIT || spec.mips != 1 ||
            spec.layers != 1 || (spec.format != VK_FORMAT_R8G8B8A8_UNORM &&
                                spec.format != VK_FORMAT_B8G8R8A8_UNORM))
          continue;
        auto key = std::make_tuple(spec.width, spec.height, spec.format);
        if (snapshot_scratch.contains(key))
          continue;
        ImageSpec scratch;
        scratch.width = spec.width;
        scratch.height = spec.height;
        scratch.format = spec.format;
        scratch.transient = true;
        scratch.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        auto image = std::make_shared<GpuImage>();
        image->r = &renderer;
        image->id = renderer.create_image(scratch);
        snapshot_scratch.emplace(key, std::move(image));
      }
    }
    if (fdm_mode > 0 && !fdm_ids[fdm_mode - 1]) {
      renderer.wait_all();
      ImageSpec fspec{};
      fspec.width = 4;
      fspec.height = 2;
      fspec.format = VK_FORMAT_R8G8_UNORM;
      fspec.usage = VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;
      fspec.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      fdm_ids[fdm_mode - 1] = renderer.create_image(fspec);
      fdm_uploaded[fdm_mode - 1] = false;
    }
    if (half_softpt_mode == 2 && !half_color_id)
      ensure_half_softpt_images(400, 180);
    else if (half_softpt_mode == 1 && !half_color_id)
      ensure_half_softpt_images(800, 360);
    if (!half_shadow_color_id)
      ensure_half_shadow_images();
    if (!half_post_copy_id)
      ensure_half_post_images();
    auto batch = renderer.begin_batch(std::max<size_t>(1, frame.size()) * 2 + 16);
    if (timestamps)
      d.vk.CmdResetQueryPool(batch->command(), timestamps->pool, 0,
                             uint32_t(frame.size() * 2 + 3));
    struct PassTiming {
      uint32_t pass, first_op, last_op, begin, end;
    };
    std::vector<PassTiming> pass_timings;
    struct CopyTiming {
      uint32_t op, begin, end;
    };
    std::vector<CopyTiming> copy_timings;
    uint32_t timestamp_used = 0;
    auto outside_timestamp = [&](VkPipelineStageFlags2 stage) {
      uint32_t index = timestamp_used++;
      if (timestamps)
        d.vk.CmdWriteTimestamp2(batch->command(), stage, timestamps->pool,
                                index);
      return index;
    };
    if (timestamps && !profile_ops)
      outside_timestamp(VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    std::unordered_map<ResourceId, GpuImage *> uploads;
    auto stage_upload = [&](const auto &image) {
      if (image && !image->upload_data.empty())
        uploads.emplace(image->id, resource_pointer(image));
    };
    for (const auto &op : frame) {
      for (uint8_t k = 0; k < op.texture_keep_count; ++k)
        stage_upload(op.texture_keep[k]);
      stage_upload(op.copy_source);
      stage_upload(op.copy_destination);
    }
    size_t upload_bytes = 0;
    for (const auto &[id, image] : uploads) {
      batch->upload_image(id, image->upload_data, image->upload_regions);
      upload_bytes += image->upload_data.size();
    }
    if (profile)
      std::fprintf(stderr,
                   "[MGR Vulkan PROFILE UPLOAD] frame=%llu versions=%zu "
                   "bytes=%zu separate_upload_submits=0\n",
                   static_cast<unsigned long long>(frames), uploads.size(),
                   upload_bytes);
    using Uniform = std::optional<std::array<float, 4>>;
    struct PendingUniform {
      GpuImage *image = nullptr;
      Uniform value;
    };
    std::unordered_map<ResourceId, PendingUniform> pending_uniform;
    auto uniform = [&](const auto &image) -> Uniform {
      auto found = pending_uniform.find(image->id);
      return found == pending_uniform.end() ? image->uniform
                                            : found->second.value;
    };
    auto set_uniform = [&](const auto &image,
                           Uniform value) {
      image->upload_alpha_one=false;
      auto [entry, inserted] = pending_uniform.try_emplace(image->id);
      if (inserted)
        entry->second.image = resource_pointer(image);
      entry->second.value = value;
    };
    struct PendingDepth {
      GpuImage *image = nullptr;
      std::optional<uint32_t> value;
    };
    std::unordered_map<ResourceId, PendingDepth> pending_depth;
    auto depth_value =
        [&](const auto &image) -> std::optional<uint32_t> {
      auto found = pending_depth.find(image->id);
      return found == pending_depth.end() ? image->depth_clear_bits
                                          : found->second.value;
    };
    auto set_depth = [&](const auto &image,
                         std::optional<uint32_t> value) {
      auto [entry, inserted] = pending_depth.try_emplace(image->id);
      if (inserted)
        entry->second.image = resource_pointer(image);
      entry->second.value = value;
    };
    auto full_physical_clear = [&](const FrameOp &op,
                                   const std::shared_ptr<Surface> &surface) {
      const auto &spec = renderer.image(surface->texture->gpu->id).spec;
      return !surface->level && !surface->face && spec.mips == 1 &&
             spec.layers == 1 && op.rects.size() == 1 &&
             op.rects[0].left == 0 && op.rects[0].top == 0 &&
             op.rects[0].right == int32_t(spec.width) &&
             op.rects[0].bottom == int32_t(spec.height);
    };
    auto full_depth_value = [&](const FrameOp &op) -> std::optional<uint32_t> {
      if (op.kind != FrameOp::ClearKind || !(op.clear_flags & 2) || !op.depth ||
          !full_physical_clear(op, op.depth))
        return std::nullopt;
      auto format = renderer.image(op.depth->texture->gpu->id).spec.format;
      auto value = bits(op.clear_z);
      if ((format == VK_FORMAT_D24_UNORM_S8_UINT ||
           format == VK_FORMAT_D32_SFLOAT) &&
          (value == 0 || value == 0x3f800000))
        return value;
      return std::nullopt;
    };
    std::shared_ptr<GpuImage> discarded_depth;
    uint32_t idempotent_color_clears = 0, idempotent_depth_clears = 0;
    TargetsKey active_key{};
    uint32_t active_pass_samples = 0;
    bool active_pass_is_shadow_receiver = false;
    bool in_pass = false;
    bool small_query_pass = false;
    size_t query_group_end = SIZE_MAX;
    size_t snapshot_copy = SIZE_MAX, snapshot_end = SIZE_MAX;
    ResourceId snapshot_source = 0;
    ResourceId snapshot_seed_source = 0;
    bool final_shader_resolve = false;
    auto can_stay_in_active_pass = [&](const TargetsKey &open_key,
                                       uint32_t open_samples,
                                       bool open_is_shadow_receiver,
                                       const FrameOp &candidate) -> bool {
      if (fdm_mode > 0 && candidate.kind == FrameOp::DrawKind && candidate.ps &&
          candidate.ps->is_shadow_receiver != open_is_shadow_receiver)
        return false;
      if (targets_key(candidate) == open_key)
        return true;
      if (!merge_ds0_enabled || candidate.kind != FrameOp::DrawKind || !open_key.depth ||
          candidate.depth || candidate.srgb_write != open_key.srgb_write)
        return false;
      if (base_pipeline_storage[candidate.base_pipeline].spec.samples !=
          open_samples)
        return false;
      for (size_t i = 0; i < 4; ++i)
        if ((candidate.targets[i] ? candidate.targets[i]->texture->gpu->id
                                  : 0u) != open_key.targets[i])
          return false;
      for (uint8_t k = 0; k < candidate.texture_keep_count; ++k)
        if (candidate.texture_keep[k]->id == open_key.depth)
          return false;
      return true;
    };
    std::vector<std::shared_ptr<QueryVersion>> query_completions;
    // Vulkan occlusion queries cannot cross render-pass boundaries. A legacy
    // query therefore sums one real hardware query per render-pass segment.
    // Reserve one slot for a BEGIN inside an already open pass, plus one for
    // every operation which could open a subsequent pass while it is active.
    // Copies can close passes but cannot start query segments. This
    // conservative bound avoids allocating/resetting the whole frame for EACH
    // logical query.
    std::shared_ptr<QueryVersion> reserved_query;
    for (auto &op : frame) {
      if (op.kind == FrameOp::QueryBeginKind) {
        if (reserved_query)
          throw std::logic_error("Overlapping query reservations");
        reserved_query = op.query;
        reserved_query->capacity = 1;
      } else if (op.kind == FrameOp::QueryEndKind) {
        if (reserved_query != op.query)
          throw std::logic_error("Mismatched query reservation end");
        reserved_query.reset();
      } else if (reserved_query && (op.kind == FrameOp::DrawKind ||
                                    op.kind == FrameOp::ClearKind)) {
        ++reserved_query->capacity;
      }
    }
    if (reserved_query)
      throw std::logic_error("Unclosed query reservation");
    uint64_t total_query_capacity = 0;
    uint32_t logical_queries = 0;
    for (auto &op : frame) {
      if (op.kind != FrameOp::QueryBeginKind)
        continue;
      ++logical_queries;
      total_query_capacity += op.query->capacity;
    }
    if (total_query_capacity > UINT32_MAX)
      throw std::overflow_error("Occlusion batch query capacity exceeded");
    const bool atomic_mode=shader_query_counts && shader_query_counts_supported && logical_queries &&
        uint64_t(logical_queries)*query_counter_banks*sizeof(uint32_t)<=d.caps.properties.limits.maxStorageBufferRange &&
        std::any_of(frame.begin(),frame.end(),[](const auto &op) {
          return op.kind==FrameOp::DrawKind && op.active_query && op.ps &&
                 !op.ps->normal.query_counter_spirv.empty();
        });
    std::shared_ptr<QueryVersion::CounterPool> counter_pool;
    if(atomic_mode) {
      counter_pool=std::make_shared<QueryVersion::CounterPool>();
      counter_pool->buffer=d.create_buffer(uint64_t(logical_queries)*query_counter_banks*sizeof(uint32_t),
          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      const std::vector<uint32_t> zero(size_t(logical_queries)*query_counter_banks,0);
      counter_pool->buffer.write(0,std::as_bytes(std::span(zero)));
      batch->set_query_counter_buffer(counter_pool->buffer.handle,counter_pool->buffer.size);
    }
    std::shared_ptr<OcclusionPool> occlusion_pool;
    if (batch_query_pools && total_query_capacity) {
      occlusion_pool = std::make_shared<OcclusionPool>();
      occlusion_pool->device = &d;
      VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      info.queryType = VK_QUERY_TYPE_OCCLUSION;
      info.queryCount = uint32_t(total_query_capacity);
      check(d.vk.CreateQueryPool(d.handle, &info, nullptr, &occlusion_pool->pool),
            "vkCreateQueryPool(occlusion batch)");
      d.vk.CmdResetQueryPool(batch->command(), occlusion_pool->pool, 0,
                            info.queryCount);
    }
    uint32_t first_query = 0;
    uint32_t counter_slot = 0;
    for (auto &op : frame) {
      if (op.kind != FrameOp::QueryBeginKind)
        continue;
      if(counter_pool) {
        op.query->counter_pool=counter_pool;
        op.query->counter_slot=counter_slot++*query_counter_banks;
      }
      if (occlusion_pool) {
        op.query->shared_pool = occlusion_pool;
        op.query->pool = occlusion_pool->pool;
        op.query->first_query = first_query;
        first_query += op.query->capacity;
      } else {
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = op.query->capacity;
        check(d.vk.CreateQueryPool(d.handle, &info, nullptr, &op.query->pool),
              "vkCreateQueryPool(occlusion)");
        d.vk.CmdResetQueryPool(batch->command(), op.query->pool, 0,
                              info.queryCount);
      }
    }
    if (profile && logical_queries)
      std::fprintf(stderr,
                   "[MGR Vulkan PROFILE QUERY] frame=%llu logical_queries=%u "
                   "hardware_capacity=%llu pools=%u batch=%u precise=1\n",
                   static_cast<unsigned long long>(frames), logical_queries,
                   static_cast<unsigned long long>(total_query_capacity),
                   batch_query_pools ? 1u : logical_queries,
                   batch_query_pools ? 1u : 0u);
    std::shared_ptr<QueryVersion> current_query;
    bool segment_active = false;
    auto begin_segment = [&] {
      if (!in_pass || !current_query || segment_active)
        return;
      if (current_query->used >= current_query->capacity)
        throw std::logic_error("Occlusion query segment capacity exceeded");
      d.vk.CmdBeginQuery(batch->command(), current_query->pool,
                         current_query->first_query + current_query->used,
                         VK_QUERY_CONTROL_PRECISE_BIT);
      segment_active = true;
    };
    auto end_segment = [&] {
      if (!segment_active)
        return;
      d.vk.CmdEndQuery(batch->command(), current_query->pool,
                       current_query->first_query + current_query->used);
      ++current_query->used;
      segment_active = false;
    };
    uint32_t op_index = 0;
    auto end_pass = [&] {
      if (!in_pass)
        return;
      end_segment();
      batch->end_pass();
      if (discarded_depth) {
        set_depth(discarded_depth, std::nullopt);
        discarded_depth.reset();
      }
      if (timestamps && !profile_ops) {
        pass_timings.back().end =
            outside_timestamp(VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
        pass_timings.back().last_op = op_index > 1 ? op_index - 2 : 0;
      }
      if (detail)
        std::fprintf(stderr, "[MGR Vulkan PROFILE PASS] end=%u\n",
                     current_pass);
      in_pass = false;
      active_key = {};
      active_pass_samples = 0;
      small_query_pass = false;
      query_group_end = SIZE_MAX;
      snapshot_copy = snapshot_end = SIZE_MAX;
      snapshot_source = 0;
      snapshot_seed_source = 0;
      final_shader_resolve = false;
    };
    struct TimestampEnd {
      Device &device;
      VkCommandBuffer command;
      VkQueryPool pool;
      uint32_t index;
      ~TimestampEnd() {
        if (pool)
          device.vk.CmdWriteTimestamp2(
              command, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, pool, index);
      }
    };
    size_t mp_skip_remaining = 0;
    bool half_softpt_done = false;
    bool half_comp_pending = false;
    ResourceId half_src_lin_depth = 0;
    std::vector<size_t> half_softpt_ops;
    if (half_softpt_mode != 0 && half_color_id) {
      for (size_t i = 0; i < frame.size(); ++i) {
        const auto &fo = frame[i];
        if (fo.kind == FrameOp::DrawKind && fo.ps &&
            fo.ps->normal.debug_label.find("espshadersoftpt3d") != std::string::npos &&
            fo.draw.fragment_textures[1].image &&
            fo.targets[0] &&
            renderer.image(fo.targets[0]->texture->gpu->id).spec.width == 1600 &&
            renderer.image(fo.targets[0]->texture->gpu->id).spec.height == 720) {
          half_softpt_ops.push_back(i);
        }
      }
    }

    ResourceId shadow_mask_id = 0, shadow_ds_id = 0;
    bool shadow_r8_safe = false;
    for (const auto &fo : frame) {
      if (fo.kind == FrameOp::DrawKind && fo.ps && fo.ps->is_shadow_receiver &&
          fo.targets[0] && !fo.targets[1] && !fo.targets[2] && !fo.targets[3] &&
          fo.depth) {
        const auto &tspec = renderer.image(fo.targets[0]->texture->gpu->id).spec;
        if (tspec.width == 1600 && tspec.height == 720) {
          if (!shadow_mask_id) {
            shadow_mask_id = fo.targets[0]->texture->gpu->id;
            shadow_ds_id = fo.depth->texture->gpu->id;
            shadow_r8_safe = true;
          } else if (shadow_mask_id != fo.targets[0]->texture->gpu->id ||
                     shadow_ds_id != fo.depth->texture->gpu->id) {
            shadow_r8_safe = false;
            break;
          }
        }
      }
    }
    if (shadow_r8_safe) {
      for (const auto &fo : frame) {
        if (fo.kind == FrameOp::CopyKind) {
          if ((fo.copy_source && (fo.copy_source->id == shadow_mask_id || fo.copy_source->id == shadow_ds_id)) ||
              (fo.copy_destination && (fo.copy_destination->id == shadow_mask_id || fo.copy_destination->id == shadow_ds_id))) {
            shadow_r8_safe = false;
            break;
          }
        } else if (fo.kind == FrameOp::ClearKind) {
          bool hit_rt = fo.targets[0] && fo.targets[0]->texture->gpu->id == shadow_mask_id;
          bool hit_ds = fo.depth && fo.depth->texture->gpu->id == shadow_ds_id;
          if ((fo.targets[1] && fo.targets[1]->texture->gpu->id == shadow_mask_id) ||
              (fo.targets[2] && fo.targets[2]->texture->gpu->id == shadow_mask_id) ||
              (fo.targets[3] && fo.targets[3]->texture->gpu->id == shadow_mask_id) ||
              (hit_rt != hit_ds && hit_ds)) {
            shadow_r8_safe = false;
            break;
          }
        } else if (fo.kind == FrameOp::DrawKind) {
          bool is_sr = fo.ps && fo.ps->is_shadow_receiver;
          if (!is_sr &&
              ((fo.targets[0] && fo.targets[0]->texture->gpu->id == shadow_mask_id) ||
               (fo.targets[1] && fo.targets[1]->texture->gpu->id == shadow_mask_id) ||
               (fo.targets[2] && fo.targets[2]->texture->gpu->id == shadow_mask_id) ||
               (fo.targets[3] && fo.targets[3]->texture->gpu->id == shadow_mask_id) ||
               (fo.depth && fo.depth->texture->gpu->id == shadow_ds_id))) {
            shadow_r8_safe = false;
            break;
          }
          for (uint32_t s = 0; s < 16; ++s) {
            ResourceId img = fo.draw.fragment_textures[s].image;
            if (img == shadow_ds_id || (img == shadow_mask_id && (s != 11 || is_sr))) {
              shadow_r8_safe = false;
              break;
            }
          }
          if (!shadow_r8_safe)
            break;
        }
      }
    }
    if (shadow_r8_safe && half_shadow_color_id && half_shadow_depth_id) {
      for (auto &fo : frame) {
        if (fo.kind == FrameOp::ClearKind && fo.targets[0] &&
            fo.targets[0]->texture->gpu->id == shadow_mask_id) {
          fo.targets[0] = half_shadow_color_surface;
          fo.color = (fo.color & ~0x00ff0000u) | ((fo.color & 0xffu) << 16);
          if (fo.depth && fo.depth->texture->gpu->id == shadow_ds_id)
            fo.depth = half_shadow_depth_surface;
          for (auto &r : fo.rects) {
            r.left /= 4;
            r.top /= 4;
            r.right = (r.right + 3) / 4;
            r.bottom = (r.bottom + 3) / 4;
          }
        } else if (fo.kind == FrameOp::DrawKind) {
          if (fo.ps && fo.ps->is_shadow_receiver && fo.targets[0] &&
              fo.targets[0]->texture->gpu->id == shadow_mask_id) {
            fo.targets[0] = half_shadow_color_surface;
            if (fo.depth && fo.depth->texture->gpu->id == shadow_ds_id)
              fo.depth = half_shadow_depth_surface;
            fo.draw.viewport.x *= 0.25f;
            fo.draw.viewport.y *= 0.25f;
            fo.draw.viewport.width *= 0.25f;
            fo.draw.viewport.height *= 0.25f;
            fo.draw.scissor.offset.x /= 4;
            fo.draw.scissor.offset.y /= 4;
            fo.draw.scissor.extent.width = std::max(1u, fo.draw.scissor.extent.width / 4);
            fo.draw.scissor.extent.height = std::max(1u, fo.draw.scissor.extent.height / 4);
            fo.shadow_r8 = true;
          } else if (fo.draw.fragment_textures[11].image == shadow_mask_id) {
            fo.draw.fragment_textures[11].image = half_shadow_color_id;
            if (half_sampler_id)
              fo.draw.fragment_textures[11].sampler = half_sampler_id;
          }
        }
      }
    }
    ResourceId shadow_map_id = 0, shadow_map_ds_id = 0;
    bool shadow_map_half_safe = false;
    auto is_shadow_caster_shader = [](const std::shared_ptr<Shader> &ps) {
      return ps && ps->normal.debug_label.find("modelshadershadowcaster") != std::string::npos;
    };
    for (const auto &fo : frame) {
      if (fo.kind == FrameOp::DrawKind && is_shadow_caster_shader(fo.ps) &&
          fo.targets[0] && !fo.targets[1] && !fo.targets[2] && !fo.targets[3] &&
          fo.depth) {
        const auto &tspec = renderer.image(fo.targets[0]->texture->gpu->id).spec;
        const auto &dspec = renderer.image(fo.depth->texture->gpu->id).spec;
        if (tspec.width == 1024 && tspec.height == 1024 &&
            tspec.format == VK_FORMAT_R32_SFLOAT &&
            dspec.width == 1024 && dspec.height == 1024) {
          if (!shadow_map_id) {
            shadow_map_id = fo.targets[0]->texture->gpu->id;
            shadow_map_ds_id = fo.depth->texture->gpu->id;
            shadow_map_half_safe = true;
          } else if (shadow_map_id != fo.targets[0]->texture->gpu->id ||
                     shadow_map_ds_id != fo.depth->texture->gpu->id) {
            shadow_map_half_safe = false;
            break;
          }
        }
      }
    }
    if (shadow_map_half_safe) {
      for (const auto &fo : frame) {
        if (fo.kind == FrameOp::CopyKind) {
          if ((fo.copy_source && (fo.copy_source->id == shadow_map_id || fo.copy_source->id == shadow_map_ds_id)) ||
              (fo.copy_destination && (fo.copy_destination->id == shadow_map_id || fo.copy_destination->id == shadow_map_ds_id))) {
            shadow_map_half_safe = false;
            break;
          }
        } else if (fo.kind == FrameOp::ClearKind) {
          bool hit_rt = fo.targets[0] && fo.targets[0]->texture->gpu->id == shadow_map_id;
          bool hit_ds = fo.depth && fo.depth->texture->gpu->id == shadow_map_ds_id;
          if ((fo.targets[1] && fo.targets[1]->texture->gpu->id == shadow_map_id) ||
              (fo.targets[2] && fo.targets[2]->texture->gpu->id == shadow_map_id) ||
              (fo.targets[3] && fo.targets[3]->texture->gpu->id == shadow_map_id) ||
              (hit_ds && !hit_rt)) {
            shadow_map_half_safe = false;
            break;
          }
        } else if (fo.kind == FrameOp::DrawKind) {
          bool is_sc = is_shadow_caster_shader(fo.ps);
          bool is_sr = fo.ps && fo.ps->is_shadow_receiver;
          if (!is_sc &&
              ((fo.targets[0] && fo.targets[0]->texture->gpu->id == shadow_map_id) ||
               (fo.targets[1] && fo.targets[1]->texture->gpu->id == shadow_map_id) ||
               (fo.targets[2] && fo.targets[2]->texture->gpu->id == shadow_map_id) ||
               (fo.targets[3] && fo.targets[3]->texture->gpu->id == shadow_map_id) ||
               (fo.depth && fo.depth->texture->gpu->id == shadow_map_ds_id))) {
            shadow_map_half_safe = false;
            break;
          }
          for (uint32_t s = 0; s < 16; ++s) {
            ResourceId img = fo.draw.fragment_textures[s].image;
            if (img == shadow_map_ds_id || (img == shadow_map_id && (s != 11 || !is_sr))) {
              shadow_map_half_safe = false;
              break;
            }
          }
          if (!shadow_map_half_safe)
            break;
        }
      }
    }
    if (shadow_map_half_safe && half_shadow_map_id && half_shadow_map_ds_id) {
      for (auto &fo : frame) {
        if (fo.kind == FrameOp::ClearKind && fo.targets[0] &&
            fo.targets[0]->texture->gpu->id == shadow_map_id) {
          fo.targets[0] = half_shadow_map_surface;
          if (fo.depth && fo.depth->texture->gpu->id == shadow_map_ds_id)
            fo.depth = half_shadow_map_ds_surface;
          for (auto &r : fo.rects) {
            r.left /= 2;
            r.top /= 2;
            r.right = (r.right + 1) / 2;
            r.bottom = (r.bottom + 1) / 2;
          }
        } else if (fo.kind == FrameOp::DrawKind) {
          if (is_shadow_caster_shader(fo.ps) && fo.targets[0] &&
              fo.targets[0]->texture->gpu->id == shadow_map_id) {
            fo.targets[0] = half_shadow_map_surface;
            if (fo.depth && fo.depth->texture->gpu->id == shadow_map_ds_id)
              fo.depth = half_shadow_map_ds_surface;
            fo.draw.viewport.x *= 0.5f;
            fo.draw.viewport.y *= 0.5f;
            fo.draw.viewport.width *= 0.5f;
            fo.draw.viewport.height *= 0.5f;
            fo.draw.scissor.offset.x /= 2;
            fo.draw.scissor.offset.y /= 2;
            fo.draw.scissor.extent.width = std::max(1u, fo.draw.scissor.extent.width / 2);
            fo.draw.scissor.extent.height = std::max(1u, fo.draw.scissor.extent.height / 2);
          } else if (fo.draw.fragment_textures[11].image == shadow_map_id) {
            fo.draw.fragment_textures[11].image = half_shadow_map_id;
          }
        }
      }
    }
    if (half_post_copy_id && quarter_post_copy_id) {
      for (size_t i = 0; i < frame.size(); ++i) {
        auto &cop = frame[i];
        if (cop.kind != FrameOp::CopyKind || i == snapshot_copy ||
            !cop.copy_source || !cop.copy_destination ||
            cop.source->texture->samples != VK_SAMPLE_COUNT_1_BIT ||
            cop.destination->texture->samples != VK_SAMPLE_COUNT_1_BIT)
          continue;
        const auto &ss = renderer.image(cop.copy_source->id).spec;
        const auto &ds = renderer.image(cop.copy_destination->id).spec;
        if (ss.width != 1600 || ss.height != 720 || ds.width != 1600 ||
            ds.height != 720 || ds.format != VK_FORMAT_B8G8R8A8_UNORM ||
            cop.source_rect.left != 0 || cop.source_rect.top != 0 ||
            cop.source_rect.right != 1600 || cop.source_rect.bottom != 720 ||
            cop.destination_rect.left != 0 || cop.destination_rect.top != 0 ||
            cop.destination_rect.right != 1600 || cop.destination_rect.bottom != 720)
          continue;
        ResourceId dst_id = cop.copy_destination->id;
        bool safe = true;
        bool has_shimmer = false;
        std::vector<std::pair<size_t, uint32_t>> readers;
        for (size_t j = i + 1; j < frame.size(); ++j) {
          const auto &fo = frame[j];
          if (fo.kind == FrameOp::CopyKind) {
            if (fo.copy_source && fo.copy_source->id == dst_id) {
              safe = false;
              break;
            }
            if (fo.copy_destination && fo.copy_destination->id == dst_id)
              break;
          } else if (fo.kind == FrameOp::ClearKind) {
            bool hit = (fo.targets[0] && fo.targets[0]->texture->gpu->id == dst_id) ||
                       (fo.targets[1] && fo.targets[1]->texture->gpu->id == dst_id) ||
                       (fo.targets[2] && fo.targets[2]->texture->gpu->id == dst_id) ||
                       (fo.targets[3] && fo.targets[3]->texture->gpu->id == dst_id);
            if (hit)
              break;
          } else if (fo.kind == FrameOp::DrawKind) {
            bool writes_dst = false;
            for (const auto &t : fo.targets)
              if (t && t->texture->gpu->id == dst_id)
                writes_dst = true;
            if (writes_dst) {
              safe = false;
              break;
            }
            for (uint32_t s = 0; s < 16; ++s) {
              if (fo.draw.fragment_textures[s].image == dst_id) {
                const std::string &lbl = fo.ps ? fo.ps->normal.debug_label : std::string{};
                if (s == 0 && (lbl.find("espshaderscreenblur") != std::string::npos ||
                               lbl.find("espshaderblurmask") != std::string::npos)) {
                  readers.emplace_back(j, s);
                } else if (s == 1 && lbl.find("espshadershimmer") != std::string::npos) {
                  has_shimmer = true;
                  readers.emplace_back(j, s);
                } else {
                  safe = false;
                  break;
                }
              }
            }
            if (!safe)
              break;
          }
        }
        if (safe && !readers.empty()) {
          ResourceId repl_id = has_shimmer ? half_post_copy_id : quarter_post_copy_id;
          auto repl_gpu = has_shimmer ? half_post_copy_gpu : quarter_post_copy_gpu;
          int32_t rw = has_shimmer ? 800 : 400;
          int32_t rh = has_shimmer ? 360 : 180;
          cop.copy_destination = repl_gpu;
          cop.destination_rect = {0, 0, rw, rh};
          cop.filter = 2;
          for (auto [rj, slot] : readers)
            frame[rj].draw.fragment_textures[slot].image = repl_id;
        }
      }
      for (auto &fo : frame) {
        if (fo.kind == FrameOp::DrawKind && fo.ps &&
            fo.ps->normal.debug_label.find("espshaderblurmask") != std::string::npos)
          fo.depth.reset();
      }
    }
    if (quarter_snap_copy_id) {
      // Downscale scene-refraction copies (e.g. op 959 -> 1073758278) to 400x180
      // when dst_id is never rendered to or used as a CopyKind source.
      for (size_t i = 0; i < frame.size(); ++i) {
        auto &cop = frame[i];
        if (cop.kind != FrameOp::CopyKind || !cop.copy_source || !cop.copy_destination ||
            cop.copy_destination->id == half_post_copy_id ||
            cop.copy_destination->id == quarter_post_copy_id ||
            cop.copy_destination->id == quarter_snap_copy_id ||
            cop.source->texture->samples != VK_SAMPLE_COUNT_1_BIT ||
            cop.destination->texture->samples != VK_SAMPLE_COUNT_1_BIT)
          continue;
        const auto &ss = renderer.image(cop.copy_source->id).spec;
        const auto &ds = renderer.image(cop.copy_destination->id).spec;
        if (ss.width != 1600 || ss.height != 720 || ds.width != 1600 ||
            ds.height != 720 || ds.format != VK_FORMAT_B8G8R8A8_UNORM ||
            cop.source_rect.left != 0 || cop.source_rect.top != 0 ||
            cop.source_rect.right != 1600 || cop.source_rect.bottom != 720 ||
            cop.destination_rect.left != 0 || cop.destination_rect.top != 0 ||
            cop.destination_rect.right != 1600 || cop.destination_rect.bottom != 720)
          continue;
        ResourceId dst_id = cop.copy_destination->id;
        bool snap_safe = true;
        bool has_reader = false;
        for (const auto &fo : frame) {
          if (fo.kind == FrameOp::CopyKind) {
            if (fo.copy_source && fo.copy_source->id == dst_id) {
              snap_safe = false;
              break;
            }
          } else if (fo.kind == FrameOp::ClearKind) {
            for (const auto &t : fo.targets)
              if (t && t->texture->gpu->id == dst_id)
                snap_safe = false;
            if (fo.depth && fo.depth->texture->gpu->id == dst_id)
              snap_safe = false;
          } else if (fo.kind == FrameOp::DrawKind) {
            for (const auto &t : fo.targets)
              if (t && t->texture->gpu->id == dst_id)
                snap_safe = false;
            if (fo.depth && fo.depth->texture->gpu->id == dst_id)
              snap_safe = false;
            for (uint32_t s = 0; s < 16; ++s) {
              if (fo.draw.fragment_textures[s].image == dst_id) {
                if (s == 1 || s == 12)
                  has_reader = true;
                else
                  snap_safe = false;
              }
            }
          }
          if (!snap_safe)
            break;
        }
        if (snap_safe && has_reader) {
          for (auto &fo : frame) {
            if (fo.kind == FrameOp::CopyKind && fo.copy_destination &&
                fo.copy_destination->id == dst_id) {
              fo.copy_destination = quarter_snap_copy_gpu;
              fo.destination_rect = {0, 0, 400, 180};
              fo.filter = 2;
            } else if (fo.kind == FrameOp::DrawKind) {
              for (uint32_t s = 0; s < 16; ++s)
                if (fo.draw.fragment_textures[s].image == dst_id)
                  fo.draw.fragment_textures[s].image = quarter_snap_copy_id;
            }
          }
        }
      }
    }
    // Defer tail CopyKind ops (e.g. op 1391) past compatible DrawKind ops on the
    // same (RT, DS) that do not read the copy destination, merging Pass 9 + Pass 10.
    for (size_t i = 1; i + 1 < frame.size(); ++i) {
      if (frame[i].kind != FrameOp::CopyKind || !frame[i].copy_destination)
        continue;
      const auto &prev = frame[i - 1];
      if (prev.kind != FrameOp::DrawKind)
        continue;
      auto same_targets = [](const FrameOp &a, const FrameOp &b) {
        if ((a.depth ? a.depth->texture->gpu->id : 0) !=
            (b.depth ? b.depth->texture->gpu->id : 0))
          return false;
        for (size_t t = 0; t < 4; ++t)
          if ((a.targets[t] ? a.targets[t]->texture->gpu->id : 0) !=
              (b.targets[t] ? b.targets[t]->texture->gpu->id : 0))
            return false;
        return true;
      };
      ResourceId copy_dst = frame[i].copy_destination->id;
      size_t k = i + 1;
      while (k < frame.size() && frame[k].kind == FrameOp::DrawKind &&
             same_targets(prev, frame[k])) {
        bool reads_dst = false;
        for (uint32_t s = 0; s < 16; ++s)
          if (frame[k].draw.fragment_textures[s].image == copy_dst)
            reads_dst = true;
        if (reads_dst)
          break;
        ++k;
      }
      if (k > i + 1 && k < frame.size() && frame[k].kind == FrameOp::CopyKind) {
        std::rotate(frame.begin() + i, frame.begin() + i + 1, frame.begin() + k);
        i = k - 1;
      }
    }

    for (auto &op : frame) {
      uint32_t timestamp = op_index++ * 2;
      if (mp_skip_remaining > 0) {
        --mp_skip_remaining;
        continue;
      }
      if (!half_softpt_done && !half_softpt_ops.empty() && !in_pass &&
          op_index > 2 &&
          (op.kind == FrameOp::DrawKind || op.kind == FrameOp::ClearKind) &&
          op.targets[0] &&
          op.targets[0]->texture->gpu->id !=
              frame[half_softpt_ops.front()].draw.fragment_textures[1].image) {
        half_softpt_done = true;
        end_pass();
        auto [hc_s, hc_a] = source_sync(batch->tracked_layout(half_color_id));
        batch->transition(half_color_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          hc_s, hc_a, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        std::vector<Attachment> h_atts(1);
        h_atts[0].name = "half-softpt-color";
        h_atts[0].width = half_softpt_w; h_atts[0].height = half_softpt_h;
        h_atts[0].format = VK_FORMAT_B8G8R8A8_UNORM;
        h_atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
        h_atts[0].aspects = VK_IMAGE_ASPECT_COLOR_BIT;
        h_atts[0].load = VK_ATTACHMENT_LOAD_OP_CLEAR;
        h_atts[0].store = VK_ATTACHMENT_STORE_OP_STORE;
        h_atts[0].initial_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        h_atts[0].final_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        h_atts[0].external_output = true;
        Pass hp;
        hp.name = "half-softpt";
        hp.colors = {0};
        auto hgraph = compile_render_graph(h_atts, {hp}, {});
        std::array<ResourceId, 1> hids{half_color_id};
        std::array<VkClearValue, 1> hclears{};
        hclears[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        uint32_t hpass_idx = pass_index++;
        if (timestamps && !profile_ops) {
          auto b = outside_timestamp(VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
          pass_timings.push_back({hpass_idx, op_index - 1, op_index - 1, b, b});
        }
        ResourceId src_lin_depth = frame[half_softpt_ops.front()].draw.fragment_textures[1].image;
        half_src_lin_depth = src_lin_depth;
        if (src_lin_depth && half_lin_depth_id) {
          const auto &lsrc = renderer.image(src_lin_depth).spec;
          auto [ls_s, ls_a] = source_sync(batch->tracked_layout(src_lin_depth));
          batch->transition(src_lin_depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            ls_s, ls_a, VK_PIPELINE_STAGE_2_BLIT_BIT,
                            VK_ACCESS_2_TRANSFER_READ_BIT);
          auto [ld_s, ld_a] = source_sync(batch->tracked_layout(half_lin_depth_id));
          batch->transition(half_lin_depth_id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            ld_s, ld_a, VK_PIPELINE_STAGE_2_BLIT_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT);
          VkImageBlit blit{};
          blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          blit.srcOffsets[1] = {int32_t(lsrc.width), int32_t(lsrc.height), 1};
          blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
          blit.dstOffsets[1] = {int32_t(half_softpt_w), int32_t(half_softpt_h), 1};
          d.vk.CmdBlitImage(batch->command(),
              renderer.image(src_lin_depth).handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              renderer.image(half_lin_depth_id).handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              1, &blit, VK_FILTER_NEAREST);
          batch->transition(src_lin_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
          batch->transition(half_lin_depth_id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        batch->begin_pass(hgraph.groups[0], hids, hclears, false);
        for (size_t idx : half_softpt_ops) {
          const auto &sp_op = frame[idx];
          const auto &sp_base = base_pipeline_storage[sp_op.base_pipeline];
          ResourceId sp_pipe = 0;
          if (auto it = half_softpt_pipes.find(sp_op.base_pipeline);
              it != half_softpt_pipes.end()) {
            sp_pipe = it->second;
          } else {
            PipelineSpec pspec = sp_base.spec;
            pspec.render_pass = batch->current_render_pass();
            pspec.subpass = 0;
            pspec.vertex = sp_op.vs->normal.spirv;
            pspec.fragment = (sp_base.alpha_test ? sp_op.ps->alpha.spirv : sp_op.ps->normal.spirv);
            pspec.depth_test = false;
            pspec.depth_write = false;
            pspec.stencil_test = false;
            if (!pspec.blend.empty()) {
              pspec.blend[0].alphaBlendOp = VK_BLEND_OP_ADD;
              pspec.blend[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
              pspec.blend[0].dstAlphaBlendFactor =
                  (pspec.blend[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE)
                      ? VK_BLEND_FACTOR_ONE
                      : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            }
            sp_pipe = renderer.create_pipeline(pspec);
            half_softpt_pipes.emplace(sp_op.base_pipeline, sp_pipe);
          }
          DrawState sd = sp_op.draw;
          sd.pipeline = sp_pipe;
          if (src_lin_depth && half_lin_depth_id && sd.fragment_textures[1].image == src_lin_depth)
            sd.fragment_textures[1].image = half_lin_depth_id;
          const float sp_scale = float(half_softpt_w) / 1600.0f;
          sd.viewport.x *= sp_scale; sd.viewport.y *= sp_scale;
          sd.viewport.width *= sp_scale; sd.viewport.height *= sp_scale;
          sd.scissor.offset.x = int32_t(sd.scissor.offset.x * sp_scale);
          sd.scissor.offset.y = int32_t(sd.scissor.offset.y * sp_scale);
          sd.scissor.extent.width = std::max(1u, uint32_t(sd.scissor.extent.width * sp_scale));
          sd.scissor.extent.height = std::max(1u, uint32_t(sd.scissor.extent.height * sp_scale));
          const auto &svu = sp_op.vs->normal_usage;
          const auto &spu = sp_base.alpha_test ? sp_op.ps->alpha_usage : sp_op.ps->normal_usage;
          std::span<const std::byte> svp(sp_op.vc_size ? const_arena.data() + sp_op.vc_offset : nullptr, sp_op.vc_size);
          std::span<const std::byte> spp(sp_op.pc_size ? const_arena.data() + sp_op.pc_offset : nullptr, sp_op.pc_size);
          std::span<const ConstantOverride> sov = sp_op.vs->normal.ubo_override_spirv.empty()
              ? std::span<const ConstantOverride>{}
              : std::span<const ConstantOverride>(sp_op.vs->vs_overrides);
          batch->draw_packed(sd, {sp_op.draw_streams.data(), sp_op.draw_stream_count},
                             svu, svp, spu, spp, sov);
        }
        batch->end_pass();
        if (timestamps && !profile_ops)
          pass_timings.back().end = outside_timestamp(VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
      }
      if (half_softpt_done && op.kind == FrameOp::DrawKind && op.ps &&
          op.ps->normal.debug_label.find("espshadersoftpt3d") != std::string::npos &&
          op.draw.fragment_textures[1].image &&
          op.targets[0] &&
          renderer.image(op.targets[0]->texture->gpu->id).spec.width == 1600 &&
          renderer.image(op.targets[0]->texture->gpu->id).spec.height == 720) {
        if (size_t(op_index - 1) == half_softpt_ops.front() && in_pass)
          half_comp_pending = true;
        if (half_comp_pending && in_pass) {
          half_comp_pending = false;
          DrawState cd{};
          cd.pipeline = get_half_comp_pipe(batch->current_render_pass(),
                                           batch->current_subpass());
          cd.count = 3;
          cd.instances = 1;
          cd.viewport = {0.0f, 0.0f, 1600.0f, 720.0f, 0.0f, 1.0f};
          cd.scissor = {{0, 0}, {1600, 720}};
          cd.fragment_textures[0] = {half_color_id, half_sampler_id, false};
          ConstantUsage empty_u{};
          batch->draw_packed(cd, {}, empty_u, {}, empty_u, {}, {});
        }
        continue;
      }
      // Query markers also end a planned fused range. Close before their
      // early-continue paths so a later reader sees the stored snapshot.
      if (in_pass && size_t(op_index - 1) >= snapshot_end)
        end_pass();
      if (detail && !profile_ops) {
        const BasePipelineSpec *base_spec =
            op.kind == FrameOp::DrawKind
                ? &base_pipeline_storage[op.base_pipeline]
                : nullptr;
        std::fprintf(stderr,
                     "[MGR Vulkan PROFILE OP MAP] op=%u kind=%u "
                     "RT=%u,%u,%u,%u DS=%u elements=%u depth_test=%u "
                     "depth_write=%u stencil=%u overwrite=%u VS=%s PS=%s\n",
                     op_index - 1, uint32_t(op.kind),
                     op.targets[0] ? op.targets[0]->texture->gpu->id : 0,
                     op.targets[1] ? op.targets[1]->texture->gpu->id : 0,
                     op.targets[2] ? op.targets[2]->texture->gpu->id : 0,
                     op.targets[3] ? op.targets[3]->texture->gpu->id : 0,
                     op.depth ? op.depth->texture->gpu->id : 0, op.draw.count,
                     base_spec && base_spec->spec.depth_test ? 1 : 0,
                     base_spec && base_spec->spec.depth_write ? 1 : 0,
                     base_spec && base_spec->spec.stencil_test ? 1 : 0,
                     op.full_color_overwrite ? 1 : 0,
                     op.vs ? op.vs->normal.debug_label.c_str() : "-",
                     op.ps ? op.ps->normal.debug_label.c_str() : "-");
        for (const auto &texture : op.texture_diagnostics)
          std::fprintf(stderr, "[MGR Vulkan PROFILE TEX] op=%u %s\n",
                       op_index - 1, texture.c_str());
      }
      if (timestamps && profile_ops)
        d.vk.CmdWriteTimestamp2(batch->command(),
                                VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                                timestamps->pool, timestamp);
      TimestampEnd finish{d, batch->command(),
                          timestamps && profile_ops ? timestamps->pool
                                                    : VK_NULL_HANDLE,
                          timestamp + 1};
      if (op.kind == FrameOp::EventEndKind) {
        // The whole submission's fence is a conservative completion point
        // for this marker. No pass split or separate queue submission is needed.
        query_completions.push_back(op.query);
        continue;
      }
      if (op.kind == FrameOp::ReadbackKind) {
        end_pass();
        const auto &source = op.copy_source;
        auto [src_s, src_a] = source_sync(batch->tracked_layout(source->id));
        batch->transition(source->id, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            src_s, src_a, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const auto &cpu = op.source->texture->cpu[
            op.source->face * op.source->texture->levels + op.source->level];
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, op.source->level,
                                op.source->face, 1};
        copy.imageExtent = {cpu.width, cpu.height, 1};
        d.vk.CmdCopyImageToBuffer(batch->command(), renderer.image(source->id).handle,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, op.readback->staging.handle, 1, &copy);
        d.buffer_barrier(batch->command(), op.readback->staging.handle,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        batch->transition(source->id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        continue;
      }
      if (op.kind == FrameOp::QueryBeginKind ||
          op.kind == FrameOp::QueryEndKind) {
        // Query boundaries do not require spilling the current render pass.
        // A real pass boundary still closes/reopens the hardware segment.
        if (op.kind == FrameOp::QueryBeginKind) {
          if (current_query)
            throw std::logic_error("Overlapping logical occlusion queries");
          current_query = op.query;
          if(!atomic_mode)begin_segment();
        } else {
          if (current_query != op.query)
            throw std::logic_error("Mismatched logical occlusion query end");
          end_segment();
          query_completions.push_back(op.query);
          current_query.reset();
          if (small_query_pass && op_index == query_group_end)
            end_pass();
        }
        continue;
      }
      if (op.kind == FrameOp::CopyKind) {
        if (detail) {
          const auto &src=renderer.image(op.copy_source->id),&dst=renderer.image(op.copy_destination->id);
          std::fprintf(stderr,"[MGR Vulkan PROFILE COPY OP] op=%u source=%u destination=%u source_image=%p source_memory=%p destination_image=%p destination_memory=%p source_extent=%ux%u destination_extent=%ux%u source_format=%u destination_format=%u source_mips=%u destination_mips=%u source_face=%u destination_face=%u source_level=%u destination_level=%u source_rect=%d,%d,%d,%d destination_rect=%d,%d,%d,%d filter=%u\n",
              op_index-1,op.copy_source->id,op.copy_destination->id,
              reinterpret_cast<void*>(src.handle),reinterpret_cast<void*>(src.memory),reinterpret_cast<void*>(dst.handle),reinterpret_cast<void*>(dst.memory),
              src.spec.width,src.spec.height,dst.spec.width,dst.spec.height,uint32_t(src.spec.format),uint32_t(dst.spec.format),src.spec.mips,dst.spec.mips,
              op.source->face,op.destination->face,op.source->level,op.destination->level,
              op.source_rect.left,op.source_rect.top,op.source_rect.right,op.source_rect.bottom,
              op.destination_rect.left,op.destination_rect.top,op.destination_rect.right,op.destination_rect.bottom,op.filter);
        }
        if (in_pass && op_index - 1 == snapshot_copy) {
          // StretchRect does not contribute application occlusion samples.
          end_segment();
          batch->next_subpass();
          batch->copy_color_input(snapshot_source);
          // The immediate sampled consumer needs the stored image outside
          // this pass. A tail snapshot has no third (resumed draw) subpass.
          if (snapshot_end > snapshot_copy + 1) {
            batch->next_subpass();
            if(!atomic_mode)begin_segment();
          }
          set_uniform(op.copy_destination, uniform(op.copy_source));
          continue;
        }
        end_pass();
        uint32_t copy_begin_ts = 0;
        if (timestamps && !profile_ops)
          copy_begin_ts = outside_timestamp(VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
        auto source = op.copy_source, destination = op.copy_destination;
        auto [src_s, src_a] = source_sync(batch->tracked_layout(source->id));
        auto [dst_s, dst_a] =
            source_sync(batch->tracked_layout(destination->id));
        batch->transition(source->id, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          src_s, src_a, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_READ_BIT);
        batch->transition(destination->id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          dst_s, dst_a, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const auto &source_spec = renderer.image(source->id).spec;
        const auto &destination_spec = renderer.image(destination->id).spec;
        auto source_samples = op.source->texture->samples;
        auto dest_samples = op.destination->texture->samples;
        int32_t sw = op.source_rect.right - op.source_rect.left;
        int32_t sh = op.source_rect.bottom - op.source_rect.top;
        int32_t dw = op.destination_rect.right - op.destination_rect.left;
        int32_t dh = op.destination_rect.bottom - op.destination_rect.top;
        if (source_samples != VK_SAMPLE_COUNT_1_BIT) {
          if (dest_samples != VK_SAMPLE_COUNT_1_BIT || sw != dw || sh != dh ||
              source_spec.format != destination_spec.format)
            throw std::invalid_argument(
                "Multisample resolve requires matching format/extents and "
                "single-sample destination");
          VkImageResolve resolve{};
          resolve.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, op.source->level,
                                    op.source->face, 1};
          resolve.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,
                                    op.destination->level, op.destination->face,
                                    1};
          resolve.srcOffset = {op.source_rect.left, op.source_rect.top, 0};
          resolve.dstOffset = {op.destination_rect.left,
                               op.destination_rect.top, 0};
          resolve.extent = {uint32_t(sw), uint32_t(sh), 1};
          d.vk.CmdResolveImage(
              batch->command(), renderer.image(source->id).handle,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              renderer.image(destination->id).handle,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &resolve);
        } else {
          if (dest_samples != VK_SAMPLE_COUNT_1_BIT)
            throw std::invalid_argument(
                "Blit to multisampled destination unsupported");
          if (sw > 0 && sh > 0 && sw == dw && sh == dh &&
              source_spec.format == destination_spec.format) {
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, op.source->level,
                                   op.source->face, 1};
            copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,
                                   op.destination->level, op.destination->face,
                                   1};
            copy.srcOffset = {op.source_rect.left, op.source_rect.top, 0};
            copy.dstOffset = {op.destination_rect.left,
                              op.destination_rect.top, 0};
            copy.extent = {uint32_t(sw), uint32_t(sh), 1};
            d.vk.CmdCopyImage(batch->command(),
                              renderer.image(source->id).handle,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              renderer.image(destination->id).handle,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
          } else {
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, op.source->level,
                                   op.source->face, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,
                                   op.destination->level, op.destination->face,
                                   1};
            blit.srcOffsets[0] = {op.source_rect.left, op.source_rect.top, 0};
            blit.srcOffsets[1] = {op.source_rect.right, op.source_rect.bottom,
                                  1};
            blit.dstOffsets[0] = {op.destination_rect.left,
                                  op.destination_rect.top, 0};
            blit.dstOffsets[1] = {op.destination_rect.right,
                                  op.destination_rect.bottom, 1};
            d.vk.CmdBlitImage(batch->command(),
                              renderer.image(source->id).handle,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              renderer.image(destination->id).handle,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                              op.filter == 2 ? VK_FILTER_LINEAR
                                             : VK_FILTER_NEAREST);
          }
        }
        batch->transition(source->id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        batch->transition(destination->id,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        if (timestamps && !profile_ops) {
          uint32_t copy_end_ts = outside_timestamp(VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
          copy_timings.push_back({op_index - 1, copy_begin_ts, copy_end_ts});
        }
        bool full_r32_copy =
            source_spec.format == VK_FORMAT_R32_SFLOAT &&
            destination_spec.format == VK_FORMAT_R32_SFLOAT &&
            source_spec.mips == 1 && destination_spec.mips == 1 &&
            source_spec.layers == 1 && destination_spec.layers == 1 &&
            source_spec.width == destination_spec.width &&
            source_spec.height == destination_spec.height &&
            op.source_rect.left == 0 && op.source_rect.top == 0 &&
            op.destination_rect.left == 0 && op.destination_rect.top == 0 &&
            op.source_rect.right == int32_t(source_spec.width) &&
            op.source_rect.bottom == int32_t(source_spec.height) &&
            op.destination_rect.right == int32_t(destination_spec.width) &&
            op.destination_rect.bottom == int32_t(destination_spec.height);
        set_uniform(destination, full_r32_copy ? uniform(source) : Uniform{});
        continue;
      }
      // D3D9 permits binding a newly allocated render-target texture before
      // its first write; its contents are unspecified, but Vulkan still needs
      // a legal sampled layout. Do not invent a clear or discard known data.
      // Close an unrelated pass before issuing these first-use barriers.
      if (menu_ab_mode != 0 && op.kind == FrameOp::DrawKind && op.ps) {
        const std::string &ps_name = op.ps->normal.debug_label;
        if (menu_ab_mode == 1 &&
            ps_name.find("espshadermultimoveparticleSSBAtl") != std::string::npos)
          continue;
        if (menu_ab_mode == 2 &&
            ps_name.find("espshadersoftpt3d") != std::string::npos)
          continue;
        if (menu_ab_mode == 3 &&
            ps_name.find(":modelshader") != std::string::npos &&
            op.targets[0] && op.depth &&
            base_pipeline_storage[op.base_pipeline].spec.stencil_test)
          continue;
        if (menu_ab_mode == 4 &&
            ps_name.find("espshadermultimoveparticleSSBAtl") != std::string::npos &&
            op.draw.count > 6)
          op.draw.count = 6;
      }
      if (op.kind == FrameOp::DrawKind) {
        for (uint8_t k = 0; k < op.texture_keep_count; ++k) {
          const auto &image = op.texture_keep[k];
          if (batch->tracked_layout(image->id) != VK_IMAGE_LAYOUT_UNDEFINED)
            continue;
          end_pass();
          batch->transition(image->id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
      }
      // Decide before attachment-key changes: a proven idempotent clear
      // must not spill an unrelated active render pass merely to do nothing.
      if (op.kind == FrameOp::ClearKind) {
        bool one_color =
            op.clear_flags == 1 && !op.depth && op.targets[0] &&
            std::none_of(op.targets.begin() + 1, op.targets.end(),
                         [](const auto &target) { return bool(target); });
        if (one_color && full_physical_clear(op, op.targets[0])) {
          auto image = op.targets[0]->texture->gpu;
          const auto &spec = renderer.image(image->id).spec;
          uint32_t red = (op.color >> 16) & 255;
          auto known = uniform(image);
          if (spec.format == VK_FORMAT_R32_SFLOAT && (red == 0 || red == 255) &&
              known && bits((*known)[0]) == (red ? 0x3f800000u : 0u) &&
              bits((*known)[1]) == 0 && bits((*known)[2]) == 0 &&
              bits((*known)[3]) == 0x3f800000u) {
            ++idempotent_color_clears;
            continue;
          }
        }
        bool depth_only =
            op.clear_flags == 2 && op.depth &&
            std::none_of(op.targets.begin(), op.targets.end(),
                         [](const auto &target) { return bool(target); });
        if (depth_only) {
          auto value = full_depth_value(op);
          if (value && depth_value(op.depth->texture->gpu) == value) {
            ++idempotent_depth_clears;
            continue;
          }
        }
      }
      bool cleared_by_load = false;
      TargetsKey key = targets_key(op);
      if (!in_pass || !can_stay_in_active_pass(active_key, active_pass_samples,
                                               active_pass_is_shadow_receiver,
                                               op)) {
        end_pass();
        auto pass_depth = op.depth;
        if (merge_ds0_enabled && op.kind == FrameOp::DrawKind && !pass_depth &&
            op_index < frame.size()) {
          const auto &next = frame[op_index];
          if (next.kind == FrameOp::DrawKind && next.depth &&
              next.srgb_write == op.srgb_write &&
              base_pipeline_storage[next.base_pipeline].spec.samples ==
                  base_pipeline_storage[op.base_pipeline].spec.samples) {
            bool same_rt = true;
            for (size_t i = 0; i < 4; ++i) {
              if ((next.targets[i] ? next.targets[i]->texture->gpu->id : 0u) !=
                  key.targets[i]) {
                same_rt = false;
                break;
              }
            }
            bool hazard = false;
            ResourceId next_ds_id = next.depth->texture->gpu->id;
            for (uint8_t k = 0; k < op.texture_keep_count; ++k) {
              if (op.texture_keep[k]->id == next_ds_id) {
                hazard = true;
                break;
              }
            }
            if (same_rt && !hazard) {
              pass_depth = next.depth;
              key.depth = next_ds_id;
            }
          }
        }
        active_key = key;
        std::vector<Attachment> attachments;
        std::vector<ResourceId> ids;
        Pass p;
        p.name = "game-pass";
        p.depth_behavior = op.kind == FrameOp::DrawKind
                               ? base_pipeline_storage[op.base_pipeline].depth_behavior
                               : DepthBehavior{};
        uint32_t target_width = 0, target_height = 0;
        for (uint32_t i = 0; i < 4; ++i) {
          auto s = op.targets[i];
          if (!s) {
            if (std::any_of(op.targets.begin() + i + 1, op.targets.end(),
                            [](auto &target) { return bool(target); }))
              p.colors.push_back(unused_attachment);
            continue;
          }
          if (s->level || s->face)
            throw std::invalid_argument(
                "Nonzero render subresource view needed");
          auto g = s->texture->gpu;
          auto &image = renderer.image(g->id);
          Attachment a;
          a.name = "game-color";
          a.samples = image.spec.samples;
          a.format =
              op.srgb_write && image.spec.srgb_format != VK_FORMAT_UNDEFINED
                  ? image.spec.srgb_format
                  : image.spec.format;
          if (target_width && (image.spec.width != target_width ||
                               image.spec.height != target_height)) {
            std::ostringstream error;
            error << "Color attachment extent mismatch slot=" << i
                  << " resource=" << g->id << " extent=" << image.spec.width
                  << 'x' << image.spec.height
                  << " samples=" << image.spec.samples
                  << " expected=" << target_width << 'x' << target_height;
            throw std::invalid_argument(error.str());
          }
          a.width = image.spec.width;
          a.height = image.spec.height;
          a.load = VK_ATTACHMENT_LOAD_OP_LOAD;
          a.store = VK_ATTACHMENT_STORE_OP_STORE;
          a.initial_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
          a.final_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
          a.external_input = true;
          a.external_output = true;
          if (op.kind == FrameOp::DrawKind && op.full_color_overwrite) {
            a.load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            a.external_input = false;
          }
          auto [src_s, src_a] = source_sync(batch->tracked_layout(g->id));
          batch->transition(
              g->id, a.initial_layout, src_s, src_a,
              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
              VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
          p.colors.push_back(attachments.size());
          attachments.push_back(a);
          ids.push_back(g->id);
          target_width = a.width;
          target_height = a.height;
        }
        if (pass_depth) {
          auto g = pass_depth->texture->gpu;
          auto &image = renderer.image(g->id);
          // D3D9 permits sharing a larger depth buffer with a smaller RT.
          // Framebuffer/render area use the RT extent; the larger underlying
          // depth storage and its LOAD/STORE contents remain unchanged.
          if (!target_width) {
            target_width = image.spec.width;
            target_height = image.spec.height;
          }
          auto incompatible = [&](const char *reason) {
            const BasePipelineSpec *base_spec =
                op.kind == FrameOp::DrawKind
                    ? &base_pipeline_storage[op.base_pipeline]
                    : nullptr;
            std::ostringstream error;
            error << reason << " op=" << op.kind
                  << " depth_test=" << (base_spec && base_spec->spec.depth_test)
                  << " depth_write=" << (base_spec && base_spec->spec.depth_write)
                  << " stencil_test="
                  << (base_spec && base_spec->spec.stencil_test)
                  << " clear_flags=" << op.clear_flags
                  << " depth_resource=" << g->id
                  << " depth=" << image.spec.width << 'x' << image.spec.height
                  << " depth_samples=" << image.spec.samples
                  << " RT=" << target_width << 'x' << target_height;
            for (size_t color = 0; color < op.targets.size(); ++color)
              if (op.targets[color])
                error << " color" << color
                      << "_resource=" << op.targets[color]->texture->gpu->id
                      << " samples=" << op.targets[color]->texture->samples;
            return std::invalid_argument(error.str());
          };
          if (image.spec.width < target_width ||
              image.spec.height < target_height)
            throw incompatible("Depth smaller than render target");
          Attachment a;
          a.name = "game-depth";
          a.samples = image.spec.samples;
          if (op.targets[0] && a.samples != op.targets[0]->texture->samples) {
            bool render_to_single =
                d.caps.multisampled_to_single &&
                a.samples != VK_SAMPLE_COUNT_1_BIT &&
                std::all_of(op.targets.begin(), op.targets.end(),
                            [&](const auto &target) {
                              return !target ||
                                     (target->texture->samples ==
                                          VK_SAMPLE_COUNT_1_BIT &&
                                      renderer.image(target->texture->gpu->id)
                                          .spec.multisampled_to_single);
                            });
            if (!render_to_single)
              throw incompatible("Depth/color sample count mismatch");
            p.multisampled_to_single = a.samples;
          }
          a.format = image.spec.format;
          a.aspects = image.spec.aspects;
          a.width = target_width;
          a.height = target_height;
          a.load = VK_ATTACHMENT_LOAD_OP_LOAD;
          a.store = VK_ATTACHMENT_STORE_OP_STORE;
          a.stencil_load = (a.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
                               ? VK_ATTACHMENT_LOAD_OP_LOAD
                               : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
          a.stencil_store = (a.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
                                ? VK_ATTACHMENT_STORE_OP_STORE
                                : VK_ATTACHMENT_STORE_OP_DONT_CARE;
          a.initial_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
          a.final_layout = a.initial_layout;
          a.external_input = true;
          a.external_output = true;
          auto [src_s, src_a] = source_sync(batch->tracked_layout(g->id));
          batch->transition(
              g->id, a.initial_layout, src_s, src_a,
              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                  VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
          p.depth = attachments.size();
          attachments.push_back(a);
          ids.push_back(g->id);
        }
        active_pass_is_shadow_receiver =
            (op.kind == FrameOp::DrawKind && op.ps && op.ps->is_shadow_receiver);
        active_pass_samples =
            p.multisampled_to_single
                ? uint32_t(*p.multisampled_to_single)
                : (op.targets[0] ? uint32_t(op.targets[0]->texture->samples)
                                 : (op.depth
                                        ? uint32_t(op.depth->texture->samples)
                                        : 1u));
        small_query_pass = query_small_passes && p.depth &&
            active_pass_samples == 1 && p.colors.size() == 1 &&
            p.colors[0] != unused_attachment &&
            attachments[p.colors[0]].format == VK_FORMAT_R32_SFLOAT;
        // Partition only at a completed logical query. Grouping a few draws
        // amortizes attachment traffic compared with one pass per query, while
        // retaining the driver's short-pass path. A multi-draw query is atomic
        // and may exceed the requested draw budget. Never split inside it.
        query_group_end = SIZE_MAX;
        if (small_query_pass) {
          uint32_t draws = op.kind == FrameOp::DrawKind ? 1u : 0u;
          for (size_t at = op_index; at < frame.size(); ++at) {
            const auto &candidate = frame[at];
            if (candidate.kind == FrameOp::QueryEndKind &&
                draws >= query_group_draws) {
              query_group_end = at + 1;
              break;
            }
            if (candidate.kind == FrameOp::DrawKind ||
                candidate.kind == FrameOp::ClearKind) {
              if (!can_stay_in_active_pass(active_key, active_pass_samples,
                                          active_pass_is_shadow_receiver,
                                          candidate))
                break;
              draws += candidate.kind == FrameOp::DrawKind;
            } else if (candidate.kind != FrameOp::QueryBeginKind &&
                       candidate.kind != FrameOp::QueryEndKind &&
                       candidate.kind != FrameOp::EventEndKind) {
              break;
            }
          }
        }
        // A first full-render-area clear discards no required content.
        // Preserve partial-viewport and mid-pass clears as attachment commands.
        bool full_clear = op.kind == FrameOp::ClearKind &&
                          op.rects.size() == 1 && op.rects[0].left == 0 &&
                          op.rects[0].top == 0 &&
                          op.rects[0].right == int32_t(target_width) &&
                          op.rects[0].bottom == int32_t(target_height);
        std::vector<VkClearValue> values(attachments.size());
        if (full_clear) {
          for (size_t attachment = 0; attachment < attachments.size();
               ++attachment) {
            auto &a = attachments[attachment];
            if (a.aspects & VK_IMAGE_ASPECT_COLOR_BIT) {
              if (op.clear_flags & 1) {
                a.load = VK_ATTACHMENT_LOAD_OP_CLEAR;
                auto rgba = argb(op.color);
                std::copy(rgba.begin(), rgba.end(),
                          values[attachment].color.float32);
              }
            } else {
              if (op.clear_flags & 2)
                a.load = VK_ATTACHMENT_LOAD_OP_CLEAR;
              if ((op.clear_flags & 4) &&
                  (a.aspects & VK_IMAGE_ASPECT_STENCIL_BIT))
                a.stencil_load = VK_ATTACHMENT_LOAD_OP_CLEAR;
              values[attachment].depthStencil = {op.clear_z, op.stencil};
            }
          }
          cleared_by_load = true;
        }
        // In-batch per-aspect liveness: only a proven future full clear
        // before any observer makes this pass's stored content unnecessary.
        PlannerOptions options;
        options.gmem_budget_hint_bytes = 524288;
        options.explicit_attachment_barriers = true;
        std::vector<Pass> passes{p};
        // Keep a full color snapshot and the following independent draws in
        // one renderpass. Stop before the first sampled use of the snapshot,
        // since its arbitrary UV reads still require a stored image.
        if (fuse_snapshots && !current_query && !op.srgb_write &&
            attachments.size() == (p.depth ? 2u : 1u) &&
            p.colors == std::vector<AttachmentId>{0} &&
            active_pass_samples == 1 && !p.multisampled_to_single &&
            (attachments[0].format == VK_FORMAT_R8G8B8A8_UNORM ||
             attachments[0].format == VK_FORMAT_B8G8R8A8_UNORM)) {
          size_t copy_at = op_index;
          auto no_attachment_reads = [&](const FrameOp &candidate,
                                         ResourceId extra) {
            for (uint8_t k = 0; k < candidate.texture_keep_count; ++k) {
              auto id = candidate.texture_keep[k]->id;
              if (id == extra || id == active_key.targets[0] ||
                  id == active_key.depth ||
                  batch->tracked_layout(id) == VK_IMAGE_LAYOUT_UNDEFINED)
                return false;
            }
            return true;
          };
          while (copy_at < frame.size() &&
                 frame[copy_at].kind == FrameOp::DrawKind &&
                 targets_key(frame[copy_at]) == active_key)
            ++copy_at;
          if (copy_at < frame.size() &&
              frame[copy_at].kind == FrameOp::CopyKind) {
            const auto &copy = frame[copy_at];
            auto source = copy.copy_source;
            auto destination = copy.copy_destination;
            const auto &src = renderer.image(source->id);
            const auto &dst = renderer.image(destination->id);
            auto full = [&](const std::shared_ptr<Surface> &surface,
                            const Rect &rect) {
              return !surface->level && !surface->face &&
                     rect.left == 0 && rect.top == 0 &&
                     rect.right == int32_t(target_width) &&
                     rect.bottom == int32_t(target_height);
            };
            bool eligible = source->id == active_key.targets[0] &&
                destination->id != source->id &&
                destination->id != active_key.depth &&
                src.memory != dst.memory &&
                (src.spec.usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) &&
                (dst.spec.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
                src.spec.format == dst.spec.format &&
                dst.spec.width == target_width &&
                dst.spec.height == target_height &&
                src.spec.mips == 1 && dst.spec.mips == 1 &&
                src.spec.layers == 1 && dst.spec.layers == 1 &&
                dst.spec.samples == VK_SAMPLE_COUNT_1_BIT &&
                copy.filter <= 2 && full(copy.source, copy.source_rect) &&
                full(copy.destination, copy.destination_rect);
            for (size_t i = op_index - 1; eligible && i < copy_at; ++i)
              eligible = no_attachment_reads(frame[i], destination->id);
            size_t end = copy_at + 1;
            while (eligible && end < frame.size() &&
                   frame[end].kind == FrameOp::DrawKind &&
                   can_stay_in_active_pass(active_key, active_pass_samples,
                                           active_pass_is_shadow_receiver,
                                           frame[end]) &&
                   no_attachment_reads(frame[end], destination->id))
              ++end;
            if (eligible && (fuse_snapshot_tail || end > copy_at + 1)) {
              Attachment snapshot = attachments[0];
              snapshot.name = "color-snapshot";
              snapshot.load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
              snapshot.external_input = false;
              snapshot.initial_layout = batch->tracked_layout(destination->id);
              if (snapshot.initial_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
                auto [stages, access] = source_sync(snapshot.initial_layout);
                batch->transition(destination->id,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, stages, access,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                snapshot.initial_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
              }
              Pass snapshot_pass;
              snapshot_pass.name = "full-color-snapshot";
              snapshot_pass.colors = {uint32_t(attachments.size())};
              snapshot_pass.reads = {{0, ReadKind::InputAttachment}};
              attachments.push_back(snapshot);
              ids.push_back(destination->id);
              values.emplace_back();
              passes.push_back(snapshot_pass);
              if (end > copy_at + 1)
                passes.push_back(p);
              snapshot_copy = copy_at;
              snapshot_end = end;
              snapshot_source = source->id;
              final_shader_resolve = end == copy_at + 1 &&
                  snapshot_shader_resolve &&
                  // A6xx Turnip corrupts a persistent GMEM input's STORE
                  // after switching the final subpass to sysmem. Keep that
                  // input transient/DONT_CARE, or use ordinary subpasses.
                  // Reproduced with the1600x720 twenty-tile byte oracle.
                  !attachments[0].external_output &&
                  attachments[0].store == VK_ATTACHMENT_STORE_OP_DONT_CARE &&
                  std::find(d.caps.extensions.begin(), d.caps.extensions.end(),
                            VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME) !=
                      d.caps.extensions.end();
              if (end == copy_at + 1 && snapshot_shader_resolve &&
                  qcom_snapshot_supported) {
                auto scratch = snapshot_scratch.find(std::make_tuple(
                    target_width, target_height, attachments[0].format));
                if (scratch == snapshot_scratch.end())
                  throw std::logic_error("Snapshot scratch was not reserved");
                const auto scratch_id = scratch->second->id;
                Attachment temporary = attachments[0];
                temporary.name = "transient-scene-color";
                temporary.external_input = temporary.external_output = false;
                temporary.store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                temporary.initial_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                temporary.final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                const bool seed = temporary.load == VK_ATTACHMENT_LOAD_OP_LOAD;
                if (seed)
                  temporary.load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                const auto temporary_index = uint32_t(attachments.size());
                attachments.push_back(temporary);
                ids.push_back(scratch_id);
                values.push_back(values[0]);
                auto [scratch_stages, scratch_access] =
                    source_sync(batch->tracked_layout(scratch_id));
                batch->transition(scratch_id, temporary.initial_layout,
                    scratch_stages, scratch_access,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                // The real scene is only a read-only seed input before its
                // final direct sysmem output. It never occupies/stores GMEM.
                auto &scene = attachments[0];
                scene.load = seed ? VK_ATTACHMENT_LOAD_OP_LOAD
                                  : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                scene.external_input = seed;
                if (seed) {
                  auto [stages, access] = source_sync(batch->tracked_layout(source->id));
                  scene.initial_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                  batch->transition(source->id, scene.initial_layout, stages, access,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
                  snapshot_seed_source = source->id;
                }
                p.colors = {temporary_index};
                snapshot_pass.colors = {0, temporary_index - 1};
                snapshot_pass.reads = {{temporary_index, ReadKind::InputAttachment}};
                passes = {p, snapshot_pass};
                if (seed) {
                  Pass seed_pass;
                  seed_pass.name = "scene-background-seed";
                  seed_pass.colors = {temporary_index};
                  seed_pass.reads = {{0, ReadKind::InputAttachment}};
                  passes.insert(passes.begin(), seed_pass);
                }
                snapshot_source = scratch_id;
                final_shader_resolve = true;
              }
              if (detail)
                std::fprintf(stderr,
                    "[MGR Vulkan PROFILE SNAPSHOT] first_op=%u copy_op=%zu "
                    "end_op=%zu source=%u destination=%u subpasses=%zu shader_resolve=%u seed=%u\n",
                    op_index - 1, copy_at, end, source->id, destination->id,
                    passes.size(), final_shader_resolve ? 1u : 0u,
                    snapshot_seed_source ? 1u : 0u);
            }
          }
        }
        // Analyze the complete physical pass, including draws beyond a fused
        // snapshot. Query/event markers do not close it; copies/readbacks do.
        size_t after_pass = op_index;
        while (after_pass < frame.size()) {
          const auto &candidate = frame[after_pass];
          if (small_query_pass && after_pass + 1 == query_group_end) {
            ++after_pass;
            break;
          }
          if (candidate.kind == FrameOp::QueryBeginKind ||
              candidate.kind == FrameOp::QueryEndKind ||
              candidate.kind == FrameOp::EventEndKind) {
            ++after_pass;
            continue;
          }
          if ((candidate.kind != FrameOp::DrawKind &&
               candidate.kind != FrameOp::ClearKind) ||
              !can_stay_in_active_pass(active_key, active_pass_samples,
                                       active_pass_is_shadow_receiver, candidate))
            break;
          ++after_pass;
        }
        if (snapshot_copy != SIZE_MAX)
          after_pass = snapshot_end;
        if (pass_depth && p.depth) {
          bool depth_read = false, depth_write = false;
          bool stencil_read = false, stencil_write = false;
          bool depth_changed_after_initial_clear = false;
          for (size_t at = op_index - 1; at < after_pass; ++at) {
            const auto &candidate = frame[at];
            if (!candidate.depth ||
                candidate.depth->texture->gpu->id != active_key.depth)
              continue;
            if (candidate.kind == FrameOp::ClearKind) {
              depth_write |= (candidate.clear_flags & 2) != 0;
              stencil_write |= (candidate.clear_flags & 4) != 0;
              depth_changed_after_initial_clear |=
                  at != op_index - 1 && (candidate.clear_flags & 2);
            } else if (candidate.kind == FrameOp::DrawKind) {
              const auto &base = base_pipeline_storage[candidate.base_pipeline];
              depth_read |= base.spec.depth_test;
              depth_write |= base.spec.depth_test && base.spec.depth_write;
              depth_changed_after_initial_clear |=
                  base.spec.depth_test && base.spec.depth_write;
              stencil_read |= base.spec.stencil_test;
              stencil_write |= base.depth_behavior.stencil_write;
            }
          }
          auto &a = attachments[*p.depth];
          // NONE preserves the original backing contents when this pass did
          // not modify an aspect. DONT_CARE would invalidate those contents
          // even if a later pass still needs them.
          a.external_output = false;
          if (!depth_write) {
            a.store = VK_ATTACHMENT_STORE_OP_NONE;
            if (!depth_read && d.caps.load_store_op_none)
              a.load = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
          }
          if (!stencil_write && (a.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) {
            a.stencil_store = VK_ATTACHMENT_STORE_OP_NONE;
            if (!stencil_read && d.caps.load_store_op_none)
              a.stencil_load = VK_ATTACHMENT_LOAD_OP_NONE_EXT;
          }
          auto next_clear = overwritten_before_use(
              pass_depth, VK_IMAGE_ASPECT_DEPTH_BIT, after_pass);
          auto current_value = full_depth_value(op);
          if (depth_changed_after_initial_clear)
            current_value = std::nullopt;
          else if (!current_value)
            current_value = depth_value(pass_depth->texture->gpu);
          bool retain_for_repeat = next_clear && current_value &&
              full_depth_value(frame[*next_clear]) == current_value;
          if (next_clear && !retain_for_repeat)
            a.store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
          if ((a.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) &&
              overwritten_before_use(pass_depth, VK_IMAGE_ASPECT_STENCIL_BIT,
                                     after_pass))
            a.stencil_store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
          if (detail)
            std::fprintf(stderr,
                "[MGR Vulkan PROFILE ASPECTS] at_op=%u end_op=%zu resource=%u "
                "depth_read=%u depth_write=%u stencil_read=%u stencil_write=%u\n",
                op_index - 1, after_pass, active_key.depth, depth_read,
                depth_write, stencil_read, stencil_write);
        }
        auto graph = compile_render_graph(attachments, passes, options);
        if (graph.groups.size() != 1)
          throw std::logic_error("Snapshot subpasses unexpectedly split");
        current_pass = pass_index++;
        if (detail) {
          const auto &group = graph.groups[0];
          std::fprintf(
              stderr,
              "[MGR Vulkan PROFILE PASS] begin=%u at_op=%u extent=%ux%u "
              "MSRTSS=%u folded_clear=%u tile_estimate=%llu gmem_exceeded=%u\n",
              current_pass, op_index - 1, group.width, group.height,
              p.multisampled_to_single ? uint32_t(*p.multisampled_to_single)
                                       : 0,
              cleared_by_load ? 1 : 0,
              static_cast<unsigned long long>(group.estimated_tile_bytes),
              group.exceeds_gmem_hint ? 1 : 0);
          for (const auto &subpass : group.subpasses)
            std::fprintf(
                stderr,
                "[MGR Vulkan PROFILE PASS] pass=%u LRZ_eligible=%u reason=%s\n",
                current_pass, subpass.lrz.candidate ? 1 : 0,
                subpass.lrz.reason.c_str());
          for (size_t i = 0; i < attachments.size(); ++i) {
            const auto &a = attachments[i];
            std::fprintf(
                stderr,
                "[MGR Vulkan PROFILE PASS] pass=%u attachment=%zu resource=%u "
                "format=%u samples=%u load=%u store=%u stencil_load=%u "
                "stencil_store=%u\n",
                current_pass, i, ids[i], uint32_t(a.format),
                uint32_t(a.samples), uint32_t(a.load), uint32_t(a.store),
                uint32_t(a.stencil_load), uint32_t(a.stencil_store));
          }
        }
        if (timestamps && !profile_ops) {
          auto begin = outside_timestamp(VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
          pass_timings.push_back(
              {current_pass, op_index - 1, op_index - 1, begin, begin});
        }
        discarded_depth = pass_depth && p.depth &&
                                  attachments[*p.depth].store ==
                                      VK_ATTACHMENT_STORE_OP_DONT_CARE
                              ? pass_depth->texture->gpu
                              : nullptr;
        // A seed subpass first references scratch/input before depth. The
        // planner's local framebuffer order therefore differs from the
        // logical attachment vector; bind IDs and clear values in that order.
        std::vector<ResourceId> framebuffer_ids;
        std::vector<VkClearValue> framebuffer_values;
        for (auto logical : graph.groups[0].attachment_ids) {
          framebuffer_ids.push_back(ids.at(logical));
          framebuffer_values.push_back(values.at(logical));
        }
        // A physical pass number changes with clears, fusion and A/B skips.
        // Approve every draw in the complete pass by its shader contract;
        // the first draw alone says nothing about later hair/model draws.
        const bool is_shadow_caster_pass =
            (graph.groups[0].width == 1024 || graph.groups[0].width == 512) &&
            graph.groups[0].height == graph.groups[0].width &&
            graph.groups[0].subpasses.size() == 1 &&
            !attachments.empty() &&
            attachments[0].format == VK_FORMAT_R32_SFLOAT;
        bool fdm_safe = (is_shadow_caster_pass ||
            (graph.groups[0].width == 1600 &&
             graph.groups[0].height == 720 &&
             graph.groups[0].subpasses.size() == 1 &&
             !attachments.empty() &&
             attachments[0].format == VK_FORMAT_B8G8R8A8_UNORM));
        uint32_t fdm_draws = 0;
        for (size_t at = op_index - 1; fdm_safe && at < after_pass; ++at) {
          const auto &candidate = frame[at];
          if (candidate.kind == FrameOp::ClearKind)
            continue;
          if (candidate.kind != FrameOp::DrawKind || !candidate.ps ||
              candidate.active_query) {
            fdm_safe = false;
            break;
          }
          if (!is_shadow_caster_pass) {
            const auto &spec = base_pipeline_storage[candidate.base_pipeline].spec;
            const auto &label = candidate.ps->normal.debug_label;
            fdm_safe = (candidate.ps->is_shadow_receiver && !spec.depth_write) ||
                ((label.find(":espshader") != std::string::npos ||
                  label.find(":EspShader") != std::string::npos) &&
                 !spec.depth_write && !spec.stencil_test);
          }
          ++fdm_draws;
        }
        fdm_safe = fdm_safe && fdm_draws != 0;
        if (detail && fdm_mode > 0)
          std::fprintf(stderr,
              "[MGR Vulkan FDM CONTRACT] first_op=%u end_op=%zu pass=%u "
              "eligible=%u draws=%u subpasses=%zu policy=%u\n",
              op_index - 1, after_pass, current_pass, fdm_safe ? 1u : 0u,
              fdm_draws, graph.groups[0].subpasses.size(), fdm_mode);
        if (fdm_mode > 0 && fdm_ids[fdm_mode - 1] && fdm_safe) {
          uint32_t slot = fdm_mode - 1;
          if (!fdm_uploaded[slot]) {
            uint8_t val = slot == 0 ? 127u : 63u;
            std::array<std::byte, 16> data;
            data.fill(static_cast<std::byte>(val));
            VkBufferImageCopy region{};
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.layerCount = 1;
            region.imageExtent = {4, 2, 1};
            batch->upload_image(fdm_ids[slot], data, std::span<const VkBufferImageCopy>(&region, 1));
            fdm_uploaded[slot] = true;
          }
          if (batch->tracked_layout(fdm_ids[slot]) !=
              VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT) {
            batch->transition(
                fdm_ids[slot], VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_DENSITY_PROCESS_BIT_EXT,
                VK_ACCESS_2_FRAGMENT_DENSITY_MAP_READ_BIT_EXT);
          }
          VkAttachmentDescription2 fdm_att{
              VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2};
          fdm_att.format = VK_FORMAT_R8G8_UNORM;
          fdm_att.samples = VK_SAMPLE_COUNT_1_BIT;
          fdm_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
          fdm_att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
          fdm_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
          fdm_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
          fdm_att.initialLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
          fdm_att.finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
          graph.groups[0].fdm_attachment =
              static_cast<uint32_t>(graph.groups[0].attachments.size());
          graph.groups[0].attachments.push_back(fdm_att);
          graph.groups[0].attachment_ids.push_back(graph.groups[0].fdm_attachment);
          framebuffer_ids.push_back(fdm_ids[slot]);
          framebuffer_values.push_back(VkClearValue{});
        }
        batch->begin_pass(graph.groups[0], framebuffer_ids, framebuffer_values,
                           final_shader_resolve);
        in_pass = true;
        if (snapshot_seed_source) {
          batch->copy_color_input(snapshot_seed_source);
          batch->next_subpass();
        }
        if(!atomic_mode)begin_segment();
      }
      if (op.kind == FrameOp::ClearKind) {
        if (op.depth && (op.clear_flags & 2))
          set_depth(op.depth->texture->gpu, full_depth_value(op));
        for (const auto &target : op.targets) {
          if (!target || !(op.clear_flags & 1))
            continue;
          auto image = target->texture->gpu;
          const auto &spec = renderer.image(image->id).spec;
          uint32_t r = op.color >> 16 & 255;
          bool known = spec.format == VK_FORMAT_R32_SFLOAT && spec.mips == 1 &&
                       spec.layers == 1 && !target->level && !target->face &&
                       op.rects.size() == 1 && op.rects[0].left == 0 &&
                       op.rects[0].top == 0 &&
                       op.rects[0].right == int32_t(spec.width) &&
                       op.rects[0].bottom == int32_t(spec.height) &&
                       (r == 0 || r == 255);
          set_uniform(image, known ? Uniform{std::array<float, 4>{
                                         r == 0 ? 0.0f : 1.0f, 0, 0, 1}}
                                   : Uniform{});
        }
        if (cleared_by_load)
          continue;
        std::vector<VkClearAttachment> clear;
        if (op.clear_flags & 1)
          for (uint32_t i = 0; i < op.targets.size(); ++i)
            if (op.targets[i]) {
              VkClearAttachment a{};
              a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
              a.colorAttachment = i;
              auto color = argb(op.color);
              std::copy(color.begin(), color.end(), a.clearValue.color.float32);
              clear.push_back(a);
            }
        if (op.depth && (op.clear_flags & 6)) {
          VkClearAttachment a{};
          a.aspectMask = (op.clear_flags & 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                         (op.clear_flags & 4 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
          a.aspectMask &=
              renderer.image(op.depth->texture->gpu->id).spec.aspects;
          a.clearValue.depthStencil = {op.clear_z, op.stencil};
          if (a.aspectMask)
            clear.push_back(a);
        }
        std::vector<VkClearRect> rects;
        if (op.rects.empty()) {
          auto s = op.targets[0] ? desc(op.targets[0]) : desc(op.depth);
          rects.push_back({{{0, 0}, {s.width, s.height}}, 0, 1});
        } else
          for (auto &r : op.rects)
            rects.push_back(
                {{{r.left, r.top},
                  {uint32_t(r.right - r.left), uint32_t(r.bottom - r.top)}},
                 0,
                 1});
        if (!clear.empty())
          d.vk.CmdClearAttachments(batch->command(), clear.size(), clear.data(),
                                   rects.size(), rects.data());
        continue;
      }
      const auto &base = base_pipeline_storage[op.base_pipeline];
      const auto &pixel_shader =
          base.alpha_test ? op.ps->alpha : op.ps->normal;
      const auto &available_specs = base.alpha_test
                                        ? op.ps->alpha_uniform_specs
                                        : op.ps->normal_uniform_specs;
      uint32_t enabled_uniform = 0;
      std::vector<PipelineSpec::Specialization> uniform_specs;
      auto specialize = [&](uint32_t id, uint32_t value) {
        if (available_specs.contains(id))
          uniform_specs.push_back({id, value});
      };
      if (!base.point_sprite && !pixel_shader.uniform_texture_spirv.empty()) {
        for (uint32_t slot = 0; slot < 16; ++slot) {
          const auto &sampler = op.uniform_samplers[slot];
          if (!(pixel_shader.uniform_texture_sampler_mask & (1u << slot)) ||
              !sampler.image || !available_specs.contains(64 + slot * 10))
            continue;
          auto value = uniform(sampler.image);
          if (!value)
            continue;
          enabled_uniform |= 1u << slot;
          uint32_t base_id = 64 + slot * 10;
          specialize(base_id, 1);
          for (uint32_t channel = 0; channel < 4; ++channel)
            specialize(base_id + 1 + channel, bits((*value)[channel]));
          specialize(base_id + 5, sampler.border_axes);
          for (uint32_t channel = 0; channel < 4; ++channel)
            specialize(base_id + 6 + channel, bits(sampler.border[channel]));
        }
      }
      ResourceId pipeline_id = 0;
      bool shader_count=false;
      if(atomic_mode && current_query && op.active_query && !enabled_uniform &&
          !base.point_sprite && !base.alpha_test && !base.spec.alpha_to_coverage && !pixel_shader.discard &&
          !pixel_shader.writes_depth && !pixel_shader.query_counter_spirv.empty() &&
          active_pass_samples==VK_SAMPLE_COUNT_1_BIT && op.depth && op.targets[0] &&
          std::none_of(op.targets.begin()+1,op.targets.end(),[](const auto &s){return bool(s);}) &&
          renderer.image(op.targets[0]->texture->gpu->id).spec.format==VK_FORMAT_R32_SFLOAT) {
        const auto &target=renderer.image(op.targets[0]->texture->gpu->id).spec;
        const auto bound=query_coverage_bound(base.spec.topology,op.draw.count,op.draw.instances,
                                             target.width,target.height);
        shader_count=reserve_query_counter_coverage(current_query->counter_coverage_bound,bound);
      }
      op.draw.query_counter_slot=shader_count ? current_query->counter_slot : UINT32_MAX;
      if (!enabled_uniform) {
        ResolvedPipelineKey pk{op.base_pipeline, active_key,
                               active_pass_samples, batch->render_pass(),
                               batch->subpass()};
        pk.shader_query_counter=shader_count;
        if (!shader_count && !base.alpha_test && !base.point_sprite)
          pk.post_unit_mask=op.post_unit_mask;
        if (detail && pk.post_unit_mask)
          std::fprintf(stderr,"[MGR Vulkan PROFILE UNIT PROOF] op=%u mask=%u exact_cpu_bits=1\n",
              op_index-1,unsigned(pk.post_unit_mask));
        if (!shader_count && !base.alpha_test && !base.point_sprite && op.chain_half_enabled) {
          for (uint32_t slot=0;slot<16;++slot) {
            const auto &sampler=op.uniform_samplers[slot];
            if ((op.ps->normal_alpha_one_slots&(1u<<slot)) && sampler.alpha_one_eligible &&
                sampler.image && sampler.image->upload_alpha_one)
              pk.sampler_alpha_one_mask|=uint16_t(1u<<slot);
          }
          if (detail && pk.sampler_alpha_one_mask)
            std::fprintf(stderr,"[MGR Vulkan PROFILE ALPHA PROOF] op=%u slots=0x%x uploaded_mips_exact=1 highp_alpha=1\n",
                op_index-1,unsigned(pk.sampler_alpha_one_mask));
        }
        if (!shader_count && !base.alpha_test && !base.point_sprite && op.ps->is_shadow_receiver && op.ps->normal_shadow_clip_policy)
          pk.shadow_clip_policy=op.shadow_clip_policy;
        if (!shader_count && !base.alpha_test && !base.point_sprite && op.ps->normal_shadow_gather_policy)
          pk.shadow_gather_policy=op.shadow_gather_policy;
        if (detail && pk.shadow_gather_policy)
          std::fprintf(stderr,"[MGR Vulkan PROFILE SHADOW GATHER] op=%u policy=%u nearest_1024=1 highp_depth=1\n",
              op_index-1,pk.shadow_gather_policy);
        if (!shader_count && !base.point_sprite &&
            (base.alpha_test ? op.ps->alpha_rgb_policy : op.ps->normal_rgb_policy))
          pk.rgb_half_policy = op.rgb_half_enabled && !base.spec.alpha_to_coverage ? 2u : 1u;
        if (!shader_count && !base.point_sprite &&
            (base.alpha_test ? op.ps->alpha_chain_policy : op.ps->normal_chain_policy))
          pk.chain_half_policy = pk.rgb_half_policy==2u && op.chain_half_enabled ? 2u : 1u;
        pk.shadow_r8 = op.shadow_r8;
        auto found = fast_pipelines.find(pk);
        if (found == fast_pipelines.end()) {
          PipelineSpec specification = base.spec;
          specification.render_pass = batch->render_pass();
          specification.subpass = batch->subpass();
          specification.vertex = op.vs->normal.ubo_override_spirv.empty()
                                     ? op.vs->normal.spirv
                                     : op.vs->normal.ubo_override_spirv;
          specification.fragment = shader_count ? pixel_shader.query_counter_spirv : base.point_sprite
                                       ? pixel_shader.point_sprite_spirv
                                       : pixel_shader.spirv;
          if (op.shadow_r8) {
            specification.fragment = patch_shadow_receiver_r8_spirv(specification.fragment);
            if (!specification.blend.empty())
              specification.blend[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
          }
          if (!op.depth) {
            specification.depth_test = false;
            specification.depth_write = false;
            specification.stencil_test = false;
          }
          if (!base.alpha_test && !base.point_sprite && op.ps->is_shadow_receiver && op.ps->normal_shadow_clip_policy)
            specification.fragment_specialization.push_back({302,pk.shadow_clip_policy});
          if (!shader_count && !base.alpha_test && !base.point_sprite && op.ps->normal_shadow_gather_policy)
            specification.fragment_specialization.push_back({306,pk.shadow_gather_policy});
          if (pk.rgb_half_policy)
            specification.fragment_specialization.push_back({400,pk.rgb_half_policy==2u ? 1u : 0u});
          if (pk.chain_half_policy)
            specification.fragment_specialization.push_back({401,pk.chain_half_policy==2u ? 1u : 0u});
          for (uint32_t slot=0;slot<16;++slot)
            if (pk.sampler_alpha_one_mask&(1u<<slot))
              specification.fragment_specialization.push_back({512+slot,1});
          for (uint32_t bit=0;bit<6;++bit)
            if (pk.post_unit_mask&(1u<<bit))
              specification.fragment_specialization.push_back({600+bit,1});
          pipeline_id = renderer.create_pipeline(std::move(specification));
          fast_pipelines.emplace(pk, pipeline_id);
        } else {
          pipeline_id = found->second;
        }
      } else {
        // One extra variant for the actual all-+0 cascade matrices on logos.
        // This substitutes input constants; never assume finite intermediates,
        // delete kills, force early tests, or change application UBO/API state.
        bool zero_cascade = available_specs.contains(300) &&
                            op.ps->is_shadow_receiver && op.shadow_zero_cascade;
        bool unit_bounds = false;
        if (zero_cascade) {
          specialize(300, 1);
          unit_bounds =
              available_specs.contains(301) && op.shadow_unit_bounds;
          if (unit_bounds)
            specialize(301, 1);
        }
        uniform_key_scratch.clear();
        auto append_pod = [&](const auto &v) {
          uniform_key_scratch.append(reinterpret_cast<const char *>(&v),
                                     sizeof(v));
        };
        append_pod(op.base_pipeline);
        append_pod(active_key);
        append_pod(active_pass_samples);
        append_pod(batch->render_pass());
        append_pod(batch->subpass());
        append_pod(enabled_uniform);
        append_pod(op.shadow_r8);
        for (const auto &c : uniform_specs) {
          append_pod(c.id);
          append_pod(c.value);
        }
        auto found = uniform_pipelines.find(uniform_key_scratch);
        if (found == uniform_pipelines.end()) {
          PipelineSpec specification = base.spec;
          specification.render_pass = batch->render_pass();
          specification.subpass = batch->subpass();
          specification.vertex = op.vs->normal.ubo_override_spirv.empty()
                                     ? op.vs->normal.spirv
                                     : op.vs->normal.ubo_override_spirv;
          specification.fragment = pixel_shader.uniform_texture_spirv;
          if (op.shadow_r8) {
            specification.fragment = patch_shadow_receiver_r8_spirv(specification.fragment);
            if (!specification.blend.empty())
              specification.blend[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
          }
          if (!op.depth) {
            specification.depth_test = false;
            specification.depth_write = false;
            specification.stencil_test = false;
          }
          specification.fragment_specialization.insert(
              specification.fragment_specialization.end(),
              uniform_specs.begin(), uniform_specs.end());
          pipeline_id = renderer.create_pipeline(std::move(specification));
          uniform_pipelines.emplace(uniform_key_scratch, pipeline_id);
        } else {
          pipeline_id = found->second;
        }
        if (profile || uniform_diagnostics++ < 12)
          std::fprintf(stderr,
                       "[MGR Vulkan PROFILE UNIFORM] op=%u enabled_mask=%04x "
                       "zero_cascade=%u unit_bounds=%u shader=%s\n",
                       op_index - 1, enabled_uniform, zero_cascade ? 1 : 0,
                       unit_bounds ? 1 : 0, pixel_shader.debug_label.c_str());
      }
      op.draw.pipeline = pipeline_id;
      const auto &vs_usage = op.vs->normal_usage;
      const auto &ps_usage =
          base.alpha_test ? op.ps->alpha_usage : op.ps->normal_usage;
      std::span<const std::byte> packed_vs(
          op.vc_size ? const_arena.data() + op.vc_offset : nullptr, op.vc_size);
      std::span<const std::byte> packed_ps(
          op.pc_size ? const_arena.data() + op.pc_offset : nullptr, op.pc_size);
      std::span<const ConstantOverride> overrides =
          op.vs->normal.ubo_override_spirv.empty()
              ? std::span<const ConstantOverride>{}
              : std::span<const ConstantOverride>(op.vs->vs_overrides);
      if(atomic_mode) {
        if(shader_count) {
          end_segment();
          ++current_query->counter_draws;
        } else begin_segment();
      }
      bool did_mp_batch = false;
      const bool is_mp_draw = mp_batch_enabled && op.ps &&
          op.ps->normal.debug_label.find("espshadermultimoveparticleSSBAtl") != std::string::npos &&
          op.draw.count == 1800 && op.draw.instances == 1 && op.draw.index_buffer &&
          !op.active_query;
      const bool is_sp_draw = sp_batch_enabled && op.ps &&
          op.ps->normal.debug_label.find("espshadersoftpt3d") != std::string::npos &&
          op.draw.count == 4 && op.draw.instances == 1 && !op.active_query;
      if (is_mp_draw || is_sp_draw) {
        auto same_mp_state = [&](const FrameOp &b) -> bool {
          if (b.kind != FrameOp::DrawKind || b.base_pipeline != op.base_pipeline ||
              b.active_query || b.draw.count != op.draw.count || b.draw.instances != 1 ||
              b.draw.index_buffer != op.draw.index_buffer ||
              b.draw.first != op.draw.first || b.draw.base_vertex != op.draw.base_vertex ||
              b.draw_stream_count != op.draw_stream_count ||
              b.targets != op.targets || b.depth != op.depth)
            return false;
          for (uint32_t s = 0; s < op.draw_stream_count; ++s) {
            if (b.draw_streams[s].buffer != op.draw_streams[s].buffer ||
                b.draw_streams[s].offset != op.draw_streams[s].offset)
              return false;
          }
          const uint32_t tex_slots = is_sp_draw ? 2u : 1u;
          for (uint32_t ts = 0; ts < tex_slots; ++ts) {
            const auto &ta = op.draw.fragment_textures[ts];
            const auto &tb = b.draw.fragment_textures[ts];
            if (ta.image != tb.image || ta.sampler != tb.sampler || ta.srgb != tb.srgb)
              return false;
          }
          const auto &va = op.draw.viewport;
          const auto &vb = b.draw.viewport;
          if (va.x != vb.x || va.y != vb.y || va.width != vb.width || va.height != vb.height ||
              va.minDepth != vb.minDepth || va.maxDepth != vb.maxDepth)
            return false;
          const auto &sa = op.draw.scissor;
          const auto &sb = b.draw.scissor;
          if (sa.offset.x != sb.offset.x || sa.offset.y != sb.offset.y ||
              sa.extent.width != sb.extent.width || sa.extent.height != sb.extent.height)
            return false;
          return true;
        };
        size_t run = 1;
        while (op_index - 1 + run < frame.size() &&
               op_index - 1 + run < snapshot_end &&
               same_mp_state(frame[op_index - 1 + run])) {
          ++run;
        }
        if (run >= 2) {
          auto read_c = [](const ConstantUsage &u, std::span<const std::byte> buf, uint32_t idx) {
            std::array<float, 4> out{0, 0, 0, 0};
            uint32_t off = 0;
            for (const auto &sp : u.spans) {
              if (idx * 16u >= sp.offset && idx * 16u + 16u <= sp.offset + sp.size) {
                uint32_t rel = off + (idx * 16u - sp.offset);
                if (rel + 16u <= buf.size())
                  std::memcpy(out.data(), buf.data() + rel, 16);
                break;
              }
              off += sp.size;
            }
            return out;
          };
          struct MpBatchItem {
            std::array<float, 4> m0, m1, m2, m3, p0, p1, p2, p3, color, meta;
          };
          uint32_t first_inst = 0;
          for (size_t k = 0; k < run; ++k) {
            const auto &cur = frame[op_index - 1 + k];
            std::span<const std::byte> cvs(cur.vc_size ? const_arena.data() + cur.vc_offset : nullptr, cur.vc_size);
            std::span<const std::byte> cps(cur.pc_size ? const_arena.data() + cur.pc_offset : nullptr, cur.pc_size);
            MpBatchItem it{};
            it.m0 = read_c(vs_usage, cvs, 24);
            it.m1 = read_c(vs_usage, cvs, 25);
            it.m2 = read_c(vs_usage, cvs, 26);
            it.m3 = read_c(vs_usage, cvs, 27);
            if (is_mp_draw) {
              it.p0 = read_c(vs_usage, cvs, 185);
              it.p1 = read_c(vs_usage, cvs, 187);
              it.p2 = read_c(vs_usage, cvs, 188);
              it.p3 = read_c(vs_usage, cvs, 189);
              it.color = read_c(ps_usage, cps, 184);
            } else {
              it.p0 = read_c(ps_usage, cps, 185);
              it.p1 = read_c(ps_usage, cps, 193);
              it.p2 = read_c(ps_usage, cps, 194);
              it.color = read_c(ps_usage, cps, 184);
            }
            uint32_t id = batch->push_batch_item(std::as_bytes(std::span(&it, 1)));
            if (k == 0) first_inst = id;
          }
          auto it_pipe = mp_batch_pipelines.find(op.draw.pipeline);
          ResourceId bpipe = 0;
          if (it_pipe != mp_batch_pipelines.end()) {
            bpipe = it_pipe->second;
          } else {
            PipelineSpec bspec = base.spec;
            bspec.render_pass = batch->current_render_pass();
            bspec.subpass = batch->current_subpass();
            if (is_mp_draw) {
              bspec.vertex = mgr_mp_batch_vert;
              bspec.fragment = mgr_mp_batch_frag;
            } else {
              bspec.vertex = mgr_sp_batch_vert;
              bspec.fragment = mgr_sp_batch_frag;
            }
            bpipe = renderer.create_pipeline(bspec);
            mp_batch_pipelines.emplace(op.draw.pipeline, bpipe);
          }
          DrawState bdraw = op.draw;
          bdraw.pipeline = bpipe;
          bdraw.instances = static_cast<uint32_t>(run);
          bdraw.first_instance = first_inst;
          ConstantUsage empty_u{};
          batch->draw_packed(bdraw, {op.draw_streams.data(), op.draw_stream_count},
                             empty_u, {}, empty_u, {}, {});
          mp_skip_remaining = run - 1;
          did_mp_batch = true;
          if (detail)
            std::fprintf(stderr, "[MGR Vulkan %s BATCH] op=%u batched=%zu first_inst=%u\n",
                         is_mp_draw ? "MP" : "SP", op_index - 1, run, first_inst);
        }
      }
      if (half_comp_pending && in_pass) {
        half_comp_pending = false;
        DrawState cd{};
        cd.pipeline = get_half_comp_pipe(batch->current_render_pass(),
                                         batch->current_subpass());
        cd.count = 3;
        cd.instances = 1;
        cd.viewport = {0.0f, 0.0f, 1600.0f, 720.0f, 0.0f, 1.0f};
        cd.scissor = {{0, 0}, {1600, 720}};
        cd.fragment_textures[0] = {half_color_id, half_sampler_id, false};
        ConstantUsage empty_u{};
        batch->draw_packed(cd, {}, empty_u, {}, empty_u, {}, {});
      }
      if (!did_mp_batch) {
        if (half_softpt_done && half_src_lin_depth && half_lin_depth_id &&
            op.ps && is_softpt_depth_shader(op.ps->normal.debug_label) &&
            op.draw.fragment_textures[1].image == half_src_lin_depth)
          op.draw.fragment_textures[1].image = half_lin_depth_id;
        batch->draw_packed(op.draw,
                           {op.draw_streams.data(), op.draw_stream_count},
                           vs_usage, packed_vs, ps_usage, packed_ps, overrides);
      }
      if (op.depth && base.spec.depth_write)
        set_depth(op.depth->texture->gpu, std::nullopt);
      for (size_t color = 0; color < op.targets.size(); ++color)
        if (op.targets[color] && color < base.spec.blend.size() &&
            base.spec.blend[color].colorWriteMask)
          set_uniform(op.targets[color]->texture->gpu, Uniform{});
    }
    // end_pass normally runs while entering the next op. Supply the same
    // one-past-current convention when closing the final pass.
    ++op_index;
    end_pass();
    if(counter_pool) {
      d.buffer_barrier(batch->command(),counter_pool->buffer.handle,
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
          VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
      if(profile || time_cpu) {
        uint32_t atomic_draws=0,hardware_segments=0;
        for(const auto &q : query_completions) {atomic_draws+=q->counter_draws;hardware_segments+=q->used;}
        std::fprintf(stderr,"[MGR Vulkan shader query counts] frame=%llu atomic_draws=%u hardware_segments=%u slots=%u exact=1\n",
            static_cast<unsigned long long>(frames),atomic_draws,hardware_segments,logical_queries);
      }
    }
    if (present_target &&
        batch->tracked_layout(present_target) !=
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
      auto [src_s, src_a] = source_sync(batch->tracked_layout(present_target));
      batch->transition(present_target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        src_s, src_a, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    if (timestamps && profile_ops)
      d.vk.CmdWriteTimestamp2(batch->command(),
                              VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
                              timestamps->pool, uint32_t(frame.size() * 2));
    if (timestamps && !profile_ops)
      outside_timestamp(VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    auto recorded = std::chrono::steady_clock::now();
    if (cpu_clock_valid)
      cpu_clock_valid =
          clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_recorded) == 0;
    if (record_overlap) {
      renderer.retire_previous_while_recording();
      // Releasing the previous frame can enqueue destruction, which remains
      // deferred while this command buffer is recording.
      inflight_frame.clear();
      inflight_resources.clear();
    }
    const auto previous_retired = std::chrono::steady_clock::now();
    const uint64_t submission_sequence = batch->submit();
    auto submitted = std::chrono::steady_clock::now();
    // Instrumented frames read GPU timestamps below and must be complete.
    const bool synchronous = !pipeline_frames || profile;
    if (synchronous)
      renderer.wait_all();
    auto waited = std::chrono::steady_clock::now();
    cumulative_overlap_flushes += record_overlap;
    maintenance_retire_flushes += maintenance_retire;
    if (time_cpu) {
      auto ms = [](auto end, auto begin) {
        return std::chrono::duration<double, std::milli>(end - begin).count();
      };
      double thread_ms = cpu_clock_valid
                             ? double(cpu_recorded.tv_sec - cpu_started.tv_sec) * 1000 +
                                   double(cpu_recorded.tv_nsec - cpu_started.tv_nsec) / 1e6
                             : -1;
      double record_thread_ms =
          cpu_clock_valid
              ? double(cpu_recorded.tv_sec - cpu_record_started.tv_sec) * 1000 +
                    double(cpu_recorded.tv_nsec - cpu_record_started.tv_nsec) / 1e6
              : -1;
      std::fprintf(stderr,
                   "[MGR Vulkan CPU PHASE] frame=%llu ops=%zu "
                   "prior_wait_wall_ms=%.3f plan_wall_ms=%.3f "
                   "record_wall_ms=%.3f build_thread_cpu_ms=%.3f "
                   "record_thread_cpu_ms=%.3f deferred_prior_wait_wall_ms=%.3f "
                   "submit_wall_ms=%.3f final_wait_wall_ms=%.3f "
                   "gpu_timestamps=%u record_overlap=%u maintenance_retire=%u "
                   "deferred_ids=%zu overlap_flushes=%llu "
                   "maintenance_retire_flushes=%llu flush_reason=%s "
                   "first_kind=%u\n",
                   static_cast<unsigned long long>(frames), frame.size(),
                   ms(retired, flush_started), ms(record_start, retired),
                   ms(recorded, record_start), thread_ms, record_thread_ms,
                   ms(previous_retired, recorded),
                   ms(submitted, previous_retired), ms(waited, submitted),
                   timestamps ? 1 : 0, record_overlap ? 1 : 0,
                   maintenance_retire ? 1 : 0, deferred_ids,
                   static_cast<unsigned long long>(cumulative_overlap_flushes),
                   static_cast<unsigned long long>(maintenance_retire_flushes),
                   reason, uint32_t(frame.front().kind));
    }
    for (const auto &[id, image] : uploads) {
      (void)id;
      std::vector<std::byte>{}.swap(image->upload_data);
      image->upload_regions.clear();
    }
    for (const auto &[id, pending] : pending_uniform) {
      (void)id;
      pending.image->uniform = pending.value;
    }
    for (const auto &[id, pending] : pending_depth) {
      (void)id;
      pending.image->depth_clear_bits = pending.value;
    }
    if (profile && (idempotent_color_clears || idempotent_depth_clears))
      std::fprintf(stderr,
                   "[MGR Vulkan PROFILE CLEAR] idempotent_color=%u "
                   "idempotent_depth=%u\n",
                   idempotent_color_clears, idempotent_depth_clears);
    if (profile) {
      std::fprintf(stderr,"[MGR Vulkan PROFILE PINS] frame=%llu deduplicate=%u images=%zu buffers=%zu fence_owned=1\n",
          static_cast<unsigned long long>(frames),packet_pins_enabled?1u:0u,
          frame_resources.images.owners.size(),frame_resources.buffers.owners.size());
      auto ms = [](auto end, auto begin) {
        return std::chrono::duration<double, std::milli>(end - begin).count();
      };
      std::fprintf(
          stderr,
          "[MGR Vulkan PROFILE] frame=%llu ops=%zu record_ms=%.3f "
          "submit_ms=%.3f wait_ms=%.3f instrumented=1 timestamp_bits=%u\n",
          static_cast<unsigned long long>(frames), frame.size(),
          ms(recorded, record_start), ms(submitted, recorded),
          ms(waited, submitted), d.caps.timestamp_valid_bits);
      if (timestamps && !profile_ops) {
        std::vector<uint64_t> values(timestamp_used);
        check(d.vk.GetQueryPoolResults(
                  d.handle, timestamps->pool, 0, timestamp_used,
                  values.size() * sizeof(uint64_t), values.data(),
                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT),
              "vkGetQueryPoolResults(pass timestamps)");
        uint64_t mask = d.caps.timestamp_valid_bits >= 64
                            ? UINT64_MAX
                            : (uint64_t(1) << d.caps.timestamp_valid_bits) - 1;
        auto elapsed = [&](uint32_t begin, uint32_t end) {
          return double((values[end] - values[begin]) & mask) *
                 d.caps.properties.limits.timestampPeriod / 1000000.0;
        };
        std::fprintf(
            stderr,
            "[MGR Vulkan PROFILE] frame=%llu gpu_span_ms=%.3f "
            "passes=%zu timings=outside_renderpass_spans instrumented=1\n",
            static_cast<unsigned long long>(frames),
            elapsed(0, timestamp_used - 1), pass_timings.size());
        for (const auto &pass : pass_timings)
          std::fprintf(stderr,
                       "[MGR Vulkan PROFILE PASS TIME] frame=%llu pass=%u "
                       "first_op=%u last_op=%u gpu_start_ms=%.3f "
                       "gpu_end_ms=%.3f pipeline_span_ms=%.3f\n",
                       static_cast<unsigned long long>(frames), pass.pass,
                       pass.first_op, pass.last_op, elapsed(0, pass.begin),
                       elapsed(0, pass.end), elapsed(pass.begin, pass.end));
        for (const auto &ct : copy_timings)
          std::fprintf(stderr,
                       "[MGR Vulkan PROFILE COPY TIME] frame=%llu op=%u "
                       "gpu_start_ms=%.3f gpu_end_ms=%.3f copy_ms=%.3f\n",
                       static_cast<unsigned long long>(frames), ct.op,
                       elapsed(0, ct.begin), elapsed(0, ct.end),
                       elapsed(ct.begin, ct.end));
      }
      if (timestamps && profile_ops) {
        std::vector<uint64_t> values(frame.size() * 2 + 1);
        check(d.vk.GetQueryPoolResults(
                  d.handle, timestamps->pool, 0, uint32_t(values.size()),
                  values.size() * sizeof(uint64_t), values.data(),
                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT),
              "vkGetQueryPoolResults(profile timestamps)");
        uint64_t mask = d.caps.timestamp_valid_bits >= 64
                            ? UINT64_MAX
                            : (uint64_t(1) << d.caps.timestamp_valid_bits) - 1;
        std::vector<std::pair<double, size_t>> timings;
        for (size_t i = 0; i < frame.size(); ++i) {
          uint64_t ticks = (values[2 * i + 1] - values[2 * i]) & mask;
          timings.emplace_back(double(ticks) *
                                   d.caps.properties.limits.timestampPeriod /
                                   1000000.0,
                               i);
        }
        if (detail) {
          for (size_t i = 0; i < frame.size(); ++i) {
            const auto &op = frame[i];
            std::ostringstream resources;
            for (size_t color = 0; color < op.targets.size(); ++color) {
              if (!op.targets[color])
                continue;
              auto t = op.targets[color]->texture;
              resources << " RT" << color << '=' << t->gpu->id << ':'
                        << t->width << 'x' << t->height << ':' << t->format
                        << "x" << t->samples;
            }
            if (op.depth) {
              auto t = op.depth->texture;
              resources << " DS=" << t->gpu->id << ':' << t->width << 'x'
                        << t->height << ':' << t->format << "x" << t->samples;
            }
            if (op.source)
              resources << " src=" << op.copy_source->id << ':'
                        << op.source_rect.left << ',' << op.source_rect.top
                        << ',' << op.source_rect.right << ','
                        << op.source_rect.bottom;
            if (op.destination)
              resources << " dst=" << op.copy_destination->id << ':'
                        << op.destination_rect.left << ','
                        << op.destination_rect.top << ','
                        << op.destination_rect.right << ','
                        << op.destination_rect.bottom;
            if (op.query)
              resources << " query_pool="
                        << reinterpret_cast<uintptr_t>(op.query->pool);
            for (const auto &rect : op.rects)
              resources << " clear_rect=" << rect.left << ',' << rect.top << ','
                        << rect.right << ',' << rect.bottom;
            const auto &v = op.draw.viewport;
            const auto &s = op.draw.scissor;
            const BasePipelineSpec *base_spec =
                op.kind == FrameOp::DrawKind
                    ? &base_pipeline_storage[op.base_pipeline]
                    : nullptr;
            std::fprintf(
                stderr,
                "[MGR Vulkan PROFILE OP] frame=%llu op=%zu kind=%u "
                "gpu_start_ms=%.3f gpu_end_ms=%.3f pipeline_span_ms=%.3f "
                "viewport=%g,%g,%g,%g scissor=%d,%d,%u,%u "
                "depth_test=%u depth_write=%u stencil=%u clear_flags=%u "
                "elements=%u effective_samples=%u%s VS=%s PS=%s\n",
                static_cast<unsigned long long>(frames), i, uint32_t(op.kind),
                double((values[2 * i] - values.front()) & mask) *
                    d.caps.properties.limits.timestampPeriod / 1000000.0,
                double((values[2 * i + 1] - values.front()) & mask) *
                    d.caps.properties.limits.timestampPeriod / 1000000.0,
                timings[i].first, double(v.x), double(v.y), double(v.width),
                double(v.height), s.offset.x, s.offset.y, s.extent.width,
                s.extent.height,
                base_spec && base_spec->spec.depth_test ? 1 : 0,
                base_spec && base_spec->spec.depth_write ? 1 : 0,
                base_spec && base_spec->spec.stencil_test ? 1 : 0,
                op.clear_flags, op.draw.count,
                base_spec ? uint32_t(base_spec->spec.samples) : 0u,
                resources.str().c_str(),
                op.vs ? op.vs->normal.debug_label.c_str() : "-",
                op.ps ? op.ps->normal.debug_label.c_str() : "-");
            static const VkStencilOpState empty_stencil{};
            for (auto [face, stencil] :
                 {std::pair{"front", base_spec ? base_spec->spec.stencil_front
                                               : empty_stencil},
                  std::pair{"back", base_spec ? base_spec->spec.stencil_back
                                              : empty_stencil}})
              std::fprintf(
                  stderr,
                  "[MGR Vulkan PROFILE STENCIL] op=%zu face=%s compare=%u "
                  "read_mask=%08x write_mask=%08x reference=%08x "
                  "fail=%u pass=%u depth_fail=%u active_query=%u "
                  "fragment_discard=%u fragment_depth=%u\n",
                  i, face, uint32_t(stencil.compareOp), stencil.compareMask,
                  stencil.writeMask, op.draw.stencil_reference,
                  uint32_t(stencil.failOp), uint32_t(stencil.passOp),
                  uint32_t(stencil.depthFailOp), op.active_query ? 1 : 0,
                  base_spec && base_spec->depth_behavior.fragment_discard ? 1
                                                                          : 0,
                  base_spec && base_spec->depth_behavior.fragment_depth_output
                      ? 1
                      : 0);
            for (const auto &texture : op.texture_diagnostics)
              std::fprintf(stderr, "[MGR Vulkan PROFILE TEX] op=%zu %s\n", i,
                           texture.c_str());
          }
        }
        std::sort(timings.begin(), timings.end(), std::greater<>());
        double span = double((values.back() - values.front()) & mask) *
                      d.caps.properties.limits.timestampPeriod / 1000000.0;
        std::fprintf(stderr,
                     "[MGR Vulkan PROFILE] frame=%llu gpu_span_ms=%.3f "
                     "timings=top_to_bottom_pipeline_spans instrumented=1\n",
                     static_cast<unsigned long long>(frames), span);
        for (size_t rank = 0; rank < std::min<size_t>(10, timings.size());
             ++rank) {
          auto [elapsed, index] = timings[rank];
          const auto &op = frame[index];
          auto target = op.targets[0] ? op.targets[0]
                        : op.depth    ? op.depth
                                      : op.destination;
          auto extent = target ? desc(target) : SurfaceDesc{};
          std::fprintf(
              stderr,
              "[MGR Vulkan PROFILE] rank=%zu op=%zu kind=%u gpu_ms=%.3f "
              "target=%ux%u samples=%u elements=%u VS=%s PS=%s\n",
              rank, index, uint32_t(op.kind), elapsed, extent.width,
              extent.height, target ? uint32_t(target->texture->samples) : 0,
              op.draw.count, op.vs ? op.vs->normal.debug_label.c_str() : "-",
              op.ps ? op.ps->normal.debug_label.c_str() : "-");
        }
      }
    }
    for (auto &query : query_completions) {
      query->submitted = true;
      query->submission_sequence = submission_sequence;
    }
    for (auto &op : frame)
      if (op.kind == FrameOp::ReadbackKind)
        op.readback->submission_sequence = submission_sequence;
    const_arena.clear();
    if (synchronous) {
      frame.clear();
      frame_resources.clear();
      up_arena.offset = 0;
    } else {
      // The GPU still reads this frame's vertex arena and resources: keep the
      // ops alive and let the game fill the other arena meanwhile.
      inflight_frame.swap(frame);
      frame.clear();
      inflight_resources.swap(frame_resources);
      frame_resources.clear();
      std::swap(up_arena, up_arena_spare);
      up_arena.offset = 0;
    }
  }

} // namespace mgr::vulkan
