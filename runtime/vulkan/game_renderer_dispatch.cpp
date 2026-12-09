#include "game_renderer_impl.h"

namespace mgr::vulkan {
void NativeGameRenderer::Impl::caps(uint32_t address) {
    std::array<uint32_t, 76> c{};
    c[0] = 1;
    c[2] = 0x20000;
    c[3] = 0x20000 | 0x20000000;
    c[4] = 0x20;
    c[5] = 0x8000000f;
    c[6] = 1;
    c[7] = 0x10000 | 0x20000 | 0x40000 | 0x1000000 | 0x4000000;
    c[8] = 0x00001f72;
    c[9] = 0x0ff7f191;
    c[10] = c[13] = 0xff;
    c[11] = c[12] = 0x3fff;
    c[14] = 0x84208;
    c[15] = 0x1f805;
    c[16] = c[17] = 0x03030700;
    c[19] = 0x1f;
    c[21] = 0x1f;
    c[22] = c[23] = d.caps.properties.limits.maxImageDimension2D;
    c[24] = 0;
    c[25] = c[26] = 8192;
    c[27] = uint32_t(d.caps.properties.limits.maxSamplerAnisotropy);
    c[28] = bits(1e10f);
    c[29] = c[30] = bits(-32768);
    c[31] = c[32] = bits(32768);
    c[34] = 0xff;
    c[35] = 0x100008;
    c[36] = 0x03ffffff;
    c[37] = 8;
    c[38] = 16;
    c[39] = 0x7b;
    c[40] = 8;
    c[41] = 6;
    c[44] = bits(d.caps.large_points
                     ? d.caps.properties.limits.pointSizeRange[1] : 1.0f);
    c[45] = 0xfffff;
    c[46] = 0xffffff;
    c[47] = 16;
    c[48] = 2048;
    c[49] = 0xfffe0300;
    c[50] = 256;
    c[51] = 0xffff0300;
    c[52] = bits(65504);
    c[53] = 0x51;
    c[58] = 1;
    c[59] = 0x3ff;
    c[60] = std::min(4u, d.caps.properties.limits.maxColorAttachments);
    c[61] = 0x03000000;
    c[62] = 1;
    c[63] = 24;
    c[64] = 32;
    c[65] = 4;
    c[66] = 0x1f;
    c[67] = 24;
    c[68] = 32;
    c[69] = 4;
    c[70] = 512;
    c[71] = 0x03030700;
    c[72] = c[73] = 65535;
    c[74] = c[75] = 32768;
    std::memcpy(ptr<void>(address), c.data(), sizeof(c));
  }
bool NativeGameRenderer::Impl::check_format(uint32_t fmt, uint32_t usage) {
    if (fmt == 28 && (usage & 1))
      return false;
    try {
      auto f = legacy::format(fmt);
      VkFormatProperties p{};
      d.vk.GetPhysicalDeviceFormatProperties(d.physical, f.linear, &p);
      VkFormatFeatureFlags need =
          usage & 2   ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
          : usage & 1 ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                      : VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
      return (p.optimalTilingFeatures & need) == need;
    } catch (...) {
      return false;
    }
  }
VkSampleCountFlagBits NativeGameRenderer::Impl::sample_count(uint32_t type) {
    if (!type)
      return VK_SAMPLE_COUNT_1_BIT;
    if (type != 2 && type != 4 && type != 8 && type != 16)
      throw std::invalid_argument("Unsupported legacy multisample type");
    auto mask = d.caps.properties.limits.framebufferColorSampleCounts &
                d.caps.properties.limits.framebufferDepthSampleCounts;
    if (!(mask & type))
      throw std::invalid_argument("Unsupported framebuffer sample count");
    return static_cast<VkSampleCountFlagBits>(type);
  }
void NativeGameRenderer::Impl::reset(uint32_t address) {
    flush(0, "reset");
    d.wait_idle();
    retire();
    up_arena_spare.reset();
    pp = *ptr<PresentParameters>(address);
    width = pp.width ? pp.width : 1600;
    height = pp.height ? pp.height : 720;
    pp.width = width;
    pp.height = height;
    if (!pp.format)
      pp.format = 22;
    *ptr<PresentParameters>(address) = pp;
    if (pp.quality)
      throw std::invalid_argument("Unsupported multisample quality");
    auto samples = sample_count(pp.multisample);
    std::fprintf(stderr, "[MGR Vulkan] reset PP=%ux%u msaa=%u quality=%u\n",
                 pp.width, pp.height, pp.multisample, pp.quality);
    present_resolve.reset();
    if (samples != VK_SAMPLE_COUNT_1_BIT) {
      present_resolve = std::make_shared<Surface>();
      present_resolve->texture =
          new_texture(MGR_GFX_SURFACE, width, height, 1, 1, pp.format, 0);
      gpu_texture(present_resolve->texture);
    }
    auto t = new_texture(MGR_GFX_SURFACE, width, height, 1, 1, pp.format, 0,
                         samples);
    back_surface = new_surface(t);
    drop_state(state);
    ++rs_generation;
    invalidate_sampler_cache();
    up_arena.reset();
    state.targets = {retain(back_surface), 0, 0, 0};
    bound_readback_mask = 0;
    gpu_texture(t);
    default_depth = 0;
    if (pp.auto_depth) {
      auto z = new_texture(MGR_GFX_SURFACE, width, height, 1, 2,
                           pp.depth_format, 0, samples);
      default_depth = new_surface(z);
      gpu_texture(z);
    }
    state.depth = retain(default_depth);
    state.viewport = {0, 0, width, height, 0, 1};
    state.scissor = {0, 0, int32_t(width), int32_t(height)};
    if (cb.resize)
      cb.resize(width, height);
    std::fprintf(stderr,
                 "[MGR Vulkan] native backbuffer %ux%u format=%u depth=%u\n",
                 width, height, pp.format, pp.auto_depth ? pp.depth_format : 0);
  }
void NativeGameRenderer::Impl::poll_profile_request() {
    // A private one-shot request lets the diagnostic target actual gameplay
    // without instrumenting startup or requiring another process restart.
    // Poll before enqueue/query calls so an early flush belongs to the same
    // measured frame as Present, rather than escaping its timestamp capture.
    if (profile_poll_frame == frames)
      return;
    profile_poll_frame = frames;
    if (frames % 15 == 0 && !profile_request_path.empty()) {
      std::unique_ptr<std::FILE, FileCloser> request(
          std::fopen(profile_request_path.c_str(), "r"));
      if (request) {
        std::array<char, 16> mode{};
        auto count = std::fread(mode.data(), 1, mode.size(), request.get());
        std::string_view text(mode.data(), count);
        uint32_t group_draws = 0;
        for (uint32_t n : {2u, 3u, 4u, 8u, 16u, 32u, 64u})
          if (text == "query-group-" + std::to_string(n) + "\n")
            group_draws = n;
        if(text=="astc-on\n" || text=="astc-off\n") {
          request.reset();
          if(std::remove(profile_request_path.c_str())==0) {
            flush(0,"astc_policy");
            astc_runtime_enabled=text=="astc-on\n";
            uint32_t invalidated=0;
            for(auto &[id,t]:textures) {
              (void)id;
              if(t->gpu && !t->astc_disabled && !t->usage && astc_source_format(t->format)) {
                t->gpu.reset();t->spare_gpu.clear();t->dirty=true;++invalidated;
              }
            }
            std::fprintf(stderr,"[MGR ASTC policy] frame=%llu enabled=%u invalidated=%u\n",
              static_cast<unsigned long long>(frames),astc_runtime_enabled?1u:0u,invalidated);
          }
        } else if (text == "shadow-clip-0\n" || text == "shadow-clip-1\n" || text == "shadow-clip-2\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            shadow_clip_policy=uint32_t(text[12]-'0');
            std::fprintf(stderr,"[MGR Vulkan SHADOW CLIP POLICY] frame=%llu policy=%u highp_coordinates=1\n",
                static_cast<unsigned long long>(frames),shadow_clip_policy);
          }
        } else if (text == "shadow-gather-0\n" || text == "shadow-gather-1\n" || text == "shadow-gather-2\n" || text == "shadow-gather-3\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            shadow_gather_policy=uint32_t(text[14]-'0');
            std::fprintf(stderr,"[MGR Vulkan SHADOW GATHER POLICY] frame=%llu policy=%u highp_coordinates=1 highp_depth=1\n",
                static_cast<unsigned long long>(frames),shadow_gather_policy);
          }
        } else if (text == "copy-plan-on\n" || text == "copy-plan-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            dead_copies_enabled=text=="copy-plan-on\n";
            std::fprintf(stderr,"[MGR Vulkan COPY PLAN POLICY] frame=%llu enabled=%u\n",
                static_cast<unsigned long long>(frames),dead_copies_enabled?1u:0u);
          }
        } else if (text == "shadow-fuse-on\n" || text == "shadow-fuse-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            fused_shadows_enabled=text=="shadow-fuse-on\n";
            std::fprintf(stderr,"[MGR Vulkan SHADOW FUSION POLICY] frame=%llu enabled=%u highp_coordinates=1\n",
                static_cast<unsigned long long>(frames),fused_shadows_enabled?1u:0u);
          }
        } else if (text == "menu-ab-0\n" || text == "menu-ab-1\n" || text == "menu-ab-2\n" || text == "menu-ab-3\n" || text == "menu-ab-4\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            menu_ab_mode = uint32_t(text[8] - '0');
            std::fprintf(stderr, "[MGR Vulkan MENU AB POLICY] frame=%llu mode=%u\n",
                static_cast<unsigned long long>(frames), menu_ab_mode);
          }
        } else if (text == "merge-ds0-on\n" || text == "merge-ds0-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            merge_ds0_enabled = text == "merge-ds0-on\n";
            std::fprintf(stderr, "[MGR Vulkan MERGE DS0 POLICY] frame=%llu enabled=%u\n",
                static_cast<unsigned long long>(frames), merge_ds0_enabled ? 1u : 0u);
          }
        } else if (text == "mp-batch-on\n" || text == "mp-batch-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            mp_batch_enabled = text == "mp-batch-on\n";
            std::fprintf(stderr, "[MGR Vulkan MP BATCH POLICY] frame=%llu enabled=%u\n",
                static_cast<unsigned long long>(frames), mp_batch_enabled ? 1u : 0u);
          }
        } else if (text == "model-half-on\n" || text == "model-half-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            model_half_enabled = text == "model-half-on\n";
            std::fprintf(stderr,
                "[MGR Vulkan MODEL HALF POLICY] frame=%llu enabled=%u highp_coordinates=1 highp_alpha=1\n",
                static_cast<unsigned long long>(frames), model_half_enabled ? 1u : 0u);
          }
        } else if (text == "sp-gather-on\n" || text == "sp-gather-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            softpt_gather_enabled = text == "sp-gather-on\n";
            std::fprintf(stderr,
                "[MGR Vulkan SP GATHER POLICY] frame=%llu enabled=%u fragment_storage_reads=0\n",
                static_cast<unsigned long long>(frames), softpt_gather_enabled ? 1u : 0u);
          }
        } else if (text == "sp-batch-on\n" || text == "sp-batch-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            sp_batch_enabled = text == "sp-batch-on\n";
            std::fprintf(stderr, "[MGR Vulkan SP BATCH POLICY] frame=%llu enabled=%u\n",
                static_cast<unsigned long long>(frames), sp_batch_enabled ? 1u : 0u);
          }
        } else if (text == "shadow-half-on\n" || text == "shadow-half-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            std::fprintf(stderr,
                "[MGR Vulkan SHADOW HALF POLICY] frame=%llu enabled=0 "
                "requested=%u supported=0 reason=unverified_resource_observers\n",
                static_cast<unsigned long long>(frames),
                text == "shadow-half-on\n" ? 1u : 0u);
          }
        } else if (text == "half-softpt-on\n" || text == "half-softpt-2\n" || text == "half-softpt-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            if (text == "half-softpt-off\n") {
              half_softpt_mode = 0;
            } else if (text == "half-softpt-2\n") {
              half_softpt_mode = 2;
              ensure_half_softpt_images(400, 180);
            } else {
              half_softpt_mode = 1;
              ensure_half_softpt_images(800, 360);
            }
            std::fprintf(stderr, "[MGR Vulkan HALF SOFTPT POLICY] frame=%llu mode=%u w=%u h=%u\n",
                static_cast<unsigned long long>(frames), half_softpt_mode, half_softpt_w, half_softpt_h);
          }
        } else if (text == "fdm-0\n" || text == "fdm-1\n" || text == "fdm-2\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            fdm_mode = uint32_t(text[4] - '0');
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
            std::fprintf(stderr, "[MGR Vulkan FDM POLICY] frame=%llu mode=%u\n",
                static_cast<unsigned long long>(frames), fdm_mode);
          }
        } else if (text == "packet-pins-on\n" || text == "packet-pins-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            packet_pins_enabled=text=="packet-pins-on\n";
            std::fprintf(stderr,"[MGR Vulkan PACKET PINS POLICY] frame=%llu enabled=%u fence_owned=1\n",
                static_cast<unsigned long long>(frames),packet_pins_enabled?1u:0u);
          }
        } else if (text == "post-chain-on\n" || text == "post-chain-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            post_chain_enabled=text=="post-chain-on\n";
            std::fprintf(stderr,"[MGR Vulkan POST CHAIN POLICY] frame=%llu enabled=%u highp_coordinates=1 highp_alpha=1\n",
                static_cast<unsigned long long>(frames),post_chain_enabled ? 1u : 0u);
          }
        } else if (text == "water-param-on\n" || text == "water-param-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            water_params_enabled=text=="water-param-on\n";
            std::fprintf(stderr,"[MGR Vulkan WATER PARAM POLICY] frame=%llu enabled=%u exact_cpu_bits=1 highp_coordinates=1\n",
                static_cast<unsigned long long>(frames),water_params_enabled ? 1u : 0u);
          }
        } else if (text == "snap-qcom-on\n" || text == "snap-qcom-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            snapshot_shader_resolve = text == "snap-qcom-on\n";
            const bool supported = std::find(d.caps.extensions.begin(),
                d.caps.extensions.end(), VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME) !=
                d.caps.extensions.end();
            std::fprintf(stderr,
                "[MGR Vulkan SNAPSHOT RESOLVE POLICY] frame=%llu enabled=%u supported=%u\n",
                static_cast<unsigned long long>(frames),
                snapshot_shader_resolve ? 1u : 0u, supported ? 1u : 0u);
          }
        } else if (text == "snap-tail-on\n" || text == "snap-tail-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            fuse_snapshot_tail = text == "snap-tail-on\n";
            std::fprintf(stderr,
                "[MGR Vulkan SNAPSHOT TAIL POLICY] frame=%llu enabled=%u fusion=%u\n",
                static_cast<unsigned long long>(frames),
                fuse_snapshot_tail ? 1u : 0u, fuse_snapshots ? 1u : 0u);
          }
        } else if (text == "chain-half-on\n" || text == "chain-half-off\n") {
          request.reset();
          if(std::remove(profile_request_path.c_str())==0) {
            chain_half_enabled=text=="chain-half-on\n";
            std::fprintf(stderr,"[MGR Vulkan CHAIN POLICY] frame=%llu enabled=%u highp_coordinates=1 highp_alpha=1\n",
                static_cast<unsigned long long>(frames),chain_half_enabled ? 1u : 0u);
          }
        } else if (text == "query-count-on\n" || text == "query-count-off\n") {
          request.reset();
          if(std::remove(profile_request_path.c_str())==0) {
            shader_query_counts=text=="query-count-on\n";
            std::fprintf(stderr,"[MGR Vulkan QUERY COUNT POLICY] frame=%llu enabled=%u supported=%u exact=1\n",
                static_cast<unsigned long long>(frames),shader_query_counts ? 1u : 0u,
                shader_query_counts_supported ? 1u : 0u);
          }
        } else if (text == "rgb-half-on\n" || text == "rgb-half-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            rgb_half_enabled = text == "rgb-half-on\n";
            std::fprintf(stderr,"[MGR Vulkan RGB POLICY] frame=%llu half=%u highp_coordinates=1 highp_alpha=1\n",
                static_cast<unsigned long long>(frames),rgb_half_enabled ? 1u : 0u);
          }
        } else if (text == "bilinear-mip-on\n" || text == "bilinear-mip-off\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            bilinear_mip_enabled = text == "bilinear-mip-on\n";
            for (auto &sc : sampler_cache)
              sc.valid = false;
            std::fprintf(stderr,"[MGR Vulkan MIP POLICY] frame=%llu bilinear_mip=%u\n",
                static_cast<unsigned long long>(frames),bilinear_mip_enabled ? 1u : 0u);
          }
        } else if (text == "query-small-on\n" || text == "query-small-off\n" ||
            group_draws) {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            query_small_passes = text != "query-small-off\n";
            query_group_draws = group_draws ? group_draws : 1u;
            std::fprintf(stderr,
                "[MGR Vulkan PASS POLICY] frame=%llu query_small_passes=%u "
                "group_draws=%u precise=1 draws_preserved=1\n",
                static_cast<unsigned long long>(frames), query_small_passes ? 1u : 0u,
                query_group_draws);
          }
        } else if (text == "passes\n" || text == "ops\n") {
          request.reset();
          if (std::remove(profile_request_path.c_str()) == 0) {
            profile_requested = true;
            profile_ops = text == "ops\n";
            profile_detail_dumped = false;
            std::fprintf(stderr,
                         "[MGR Vulkan PROFILE REQUEST] frame=%llu mode=%s "
                         "instrumented=1 exclude_from_acceptance=1\n",
                         static_cast<unsigned long long>(frames),
                         profile_ops ? "ops" : "passes");
          }
        }
      }
    }
  }
void NativeGameRenderer::Impl::present() {
    if (prefer_main_big_cores && !main_placement_done && frames >= 120 &&
        frame.size() >= 100 && gettid() == getpid()) {
      main_placement_done = true;
      const auto placement = prefer_high_capacity_current_thread();
      std::string from, to;
      for (int cpu : placement.original) from += (from.empty()?"":",")+std::to_string(cpu);
      for (int cpu : placement.requested) to += (to.empty()?"":",")+std::to_string(cpu);
      std::fprintf(stderr,
          "[MGR Vulkan THREAD PLACEMENT] tid=%d frame=%llu attempted=%u "
          "changed=%u error=%d original=%s requested=%s reason=%s "
          "other_existing_threads_unchanged=1\n",
          int(placement.tid),static_cast<unsigned long long>(frames),
          placement.attempted?1u:0u,placement.changed?1u:0u,placement.error,
          from.c_str(),to.c_str(),placement.reason);
    }
    auto present_start = std::chrono::steady_clock::now();
    bool profile = profile_requested || (profiling && frames % 60 == 0);
    auto target = surface(back_surface);
    if (present_resolve) {
      flush(0, "present_resolve_source");
      FrameOp op;
      op.kind = FrameOp::CopyKind;
      op.source = target;
      op.destination = present_resolve;
      native_texture(op.source->texture);
      native_texture(op.destination->texture);
      op.copy_source = gpu_texture(op.source->texture);
      op.copy_destination = gpu_texture(op.destination->texture);
      op.source_rect =
          op.destination_rect = {0, 0, int32_t(width), int32_t(height)};
      frame.push_back(std::move(op));
      target = present_resolve;
    }
    auto g = gpu_texture(target->texture);
    flush(g->id, "present");
    auto flushed = std::chrono::steady_clock::now();
    if (renderer.image_layout(g->id) != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
      auto batch = renderer.begin_batch(1);
      auto [src_s, src_a] = source_sync(batch->tracked_layout(g->id));
      batch->transition(
          g->id, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_s, src_a,
          VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
      batch->submit();
      retire();
    }
    auto ready = std::chrono::steady_clock::now();
    if (cb.present_mode)
      cb.present_mode(renderer.image(g->id), profile);
    else
      cb.present(renderer.image(g->id));
    auto presented = std::chrono::steady_clock::now();
    if (frame_log) {
      double interval_ms = previous_present_end
                               ? std::chrono::duration<double, std::milli>(
                                     presented - *previous_present_end)
                                     .count()
                               : 0;
      std::array<char, 64> interval{};
      if (previous_present_end)
        std::snprintf(interval.data(), interval.size(), "%.9f", interval_ms);
      else
        std::strcpy(interval.data(), "null");
      int written = std::fprintf(
          frame_log.get(),
          "{\"frame_id\":%llu,\"interval_ms\":%s,\"clear_merge_bool\":%s,"
          "\"draws_since_lastPresent\":%llu,\"source_width\":%u,\"source_"
          "height\":%u}\n",
          static_cast<unsigned long long>(frames), interval.data(),
          merge_clears ? "true" : "false",
          static_cast<unsigned long long>(draws - previous_present_draws),
          width, height);
      if (written < 0 || std::fflush(frame_log.get()) != 0) {
        std::fprintf(stderr,
                     "[MGR Vulkan] frame log write failed; logging disabled\n");
        frame_log.reset();
      }
      previous_present_end = presented;
      previous_present_draws = draws;
    }
    if (profile) {
      auto ms = [](auto end, auto begin) {
        return std::chrono::duration<double, std::milli>(end - begin).count();
      };
      std::fprintf(
          stderr,
          "[MGR Vulkan PROFILE] frame=%llu flush_wall_ms=%.3f "
          "ready_wall_ms=%.3f presenter_wall_ms=%.3f total_wall_ms=%.3f "
          "instrumented=1\n",
          static_cast<unsigned long long>(frames), ms(flushed, present_start),
          ms(ready, flushed), ms(presented, ready),
          ms(presented, present_start));
    }
    profile_requested = false;
    ++frames;
    choose_clear_policy();
    if (frames % 120 == 0) {
      auto now = std::chrono::steady_clock::now();
      double elapsed = std::chrono::duration<double>(now - last).count();
      std::fprintf(stderr,
                   "[MGR Vulkan] present=%llu rendered_draws=%llu fps=%.2f "
                   "resolution=%ux%u native=1 instrumented=%u\n",
                   (unsigned long long)frames, (unsigned long long)draws,
                   120 / elapsed, width, height, profiling ? 1 : 0);
      last = now;
    }
  }
int32_t NativeGameRenderer::Impl::direct3d(MgrGraphicsCall &c) {
    auto *a = c.args;
    switch (c.method) {
    case 3:
      return not_available;
    case 4:
      return 1;
    case 5: {
      auto *out = ptr<uint8_t>(a[3]);
      std::memset(out, 0, 1104);
      std::strcpy(reinterpret_cast<char *>(out), "mgr_native_vulkan");
      std::strncpy(reinterpret_cast<char *>(out + 512),
                   d.caps.properties.deviceName, 511);
      std::strcpy(reinterpret_cast<char *>(out + 1024), "\\\\.\\DISPLAY1");
      uint32_t values[4] = {d.caps.properties.vendorID,
                            d.caps.properties.deviceID, 0, 0};
      std::memcpy(out + 1064, values, sizeof(values));
      return 0;
    }
    case 6:
      return check_format(a[2], 1) ? 4 : 0;
    case 7: {
      static constexpr uint32_t modes[4][2] = {
          {1280, 720}, {1600, 720}, {1920, 1080}, {960, 540}};
      if (a[3] >= 4)
        return invalid_call;
      *ptr<DisplayMode>(a[4]) = {modes[a[3]][0], modes[a[3]][1], 60, a[2]};
      return 0;
    }
    case 8:
      *ptr<DisplayMode>(a[2]) = mode();
      return 0;
    case 9:
      return check_format(a[4], 1) ? 0 : not_available;
    case 10:
      return check_format(a[6], a[4]) ? 0 : not_available;
    case 11:
      try {
        sample_count(a[5]);
        if (a[6])
          put(a[6], 1);
        return 0;
      } catch (const std::invalid_argument &) {
        return not_available;
      }
    case 12:
      return check_format(a[5], 2) ? 0 : not_available;
    case 13:
      return check_format(a[3], 0) && check_format(a[4], 1) ? 0 : not_available;
    case 14:
      caps(a[3]);
      return 0;
    case 15:
      return 0;
    case 16:
      reset(a[5]);
      device_shell = make(MGR_GFX_DEVICE, 0);
      d3d_shell = a[0];
      put(a[6], device_shell);
      return 0;
    default:
      return invalid_call;
    }
  }
int32_t NativeGameRenderer::Impl::device(MgrGraphicsCall &c) {
    auto *a = c.args;
    switch (c.method) {
    case 3:
      return 0;
    case 4:
      return uint32_t(256 * 1024 * 1024);
    case 5:
      return 0;
    case 6:
      put(a[1], retain(d3d_shell));
      return 0;
    case 7:
      caps(a[1]);
      return 0;
    case 8:
      *ptr<DisplayMode>(a[2]) = mode();
      return 0;
    case 9: {
      uint32_t values[4] = {0, 1, pp.hwnd, 0x44};
      std::memcpy(ptr<void>(a[1]), values, sizeof(values));
      return 0;
    }
    case 11:
      return 0;
    case 12: {
      bool old = cursor;
      cursor = a[1] != 0;
      return old;
    }
    case 14:
      put(a[2], make(MGR_GFX_SWAPCHAIN, 0));
      return 0;
    case 15:
      return 1;
    case 16:
      reset(a[1]);
      return 0;
    case 17:
      present();
      return 0;
    case 18:
      if (a[1] || a[2])
        return invalid_call;
      put(a[4], retain(back_surface));
      return 0;
    case 19:
      put(a[2], 0);
      put(a[2] + 4, 0);
      return 0;
    case 20:
      return 0;
    case 21:
      std::memcpy(gamma.data(), ptr<void>(a[3]), sizeof(gamma));
      return 0;
    case 22:
      std::memcpy(ptr<void>(a[2]), gamma.data(), sizeof(gamma));
      return 0;
    case 23: {
      auto t = new_texture(MGR_GFX_TEXTURE, a[1], a[2], a[3], a[4], a[5], a[6]);
      put(a[7], t->shell);
      return 0;
    }
    case 25: {
      auto t = new_texture(MGR_GFX_CUBE, a[1], a[1], a[2], a[3], a[4], a[5]);
      put(a[6], t->shell);
      return 0;
    }
    case 26:
      put(a[5],
          create_buffer(MGR_GFX_VERTEXBUFFER, a[1], a[2], 100, a[4], a[3]));
      return 0;
    case 27:
      put(a[5], create_buffer(MGR_GFX_INDEXBUFFER, a[1], a[2], a[3], a[4], 0));
      return 0;
    case 28:
    case 29: {
      if (a[5])
        return not_available;
      auto samples = sample_count(a[4]);
      auto t = new_texture(MGR_GFX_SURFACE, a[1], a[2], 1,
                           c.method == 28 ? 1 : 2, a[3], 0, samples);
      auto shell = new_surface(t);
      gpu_texture(t);
      put(a[7], shell);
      return 0;
    }
    case 32: { // GetRenderTargetData: actual GPU copy to SYSTEMMEM shadow.
      auto source = surface(a[1]), destination = surface(a[2]);
      if (!source || !destination)
        return invalid_call;
      auto from = desc(source), to = desc(destination);
      if (source->texture->depth || destination->texture->depth ||
          !(source->texture->usage & 1) || destination->texture->pool != 2 ||
          destination->texture->usage || from.format != to.format ||
          from.width != to.width || from.height != to.height ||
          source->texture->samples != VK_SAMPLE_COUNT_1_BIT ||
          destination->texture->samples != VK_SAMPLE_COUNT_1_BIT)
        return invalid_call;
      auto &cpu = destination->texture
                      ->cpu[destination->face * destination->texture->levels +
                            destination->level];
      if (cpu.locked)
        return invalid_call;
      if (defer_readbacks)
        queue_readback(source, cpu);
      else
        readback(source->texture, source->level, source->face, cpu);
      refresh_bound_readbacks();
      destination->texture->dirty = true;
      return 0;
    }
    case 34: {
      FrameOp op;
      op.kind = FrameOp::CopyKind;
      op.source = surface(a[1]);
      op.destination = surface(a[3]);
      auto sd = desc(op.source), dd = desc(op.destination);
      op.source_rect = a[2] ? *ptr<Rect>(a[2])
                            : Rect{0, 0, int32_t(sd.width), int32_t(sd.height)};
      op.destination_rect =
          a[4] ? *ptr<Rect>(a[4])
               : Rect{0, 0, int32_t(dd.width), int32_t(dd.height)};
      op.filter = a[5];
      native_texture(op.source->texture);
      native_texture(op.destination->texture);
      op.copy_source = gpu_texture(op.source->texture);
      op.copy_destination = gpu_texture(op.destination->texture);
      frame.push_back(op);
      return 0;
    }
    case 36: {
      auto t = new_texture(MGR_GFX_SURFACE, a[1], a[2], 1, 0, a[3], a[4]);
      put(a[5], new_surface(t));
      return 0;
    }
    case 37:
      if (a[1] >= 4)
        return invalid_call;
      if (a[2] && (!surface(a[2])->texture->render_target ||
                   surface(a[2])->texture->depth))
        return invalid_call;
      bind(state.targets[a[1]], a[2]);
      if (a[1] == 0 && a[2]) {
        auto s = desc(surface(a[2]));
        state.viewport = {0, 0, s.width, s.height, 0, 1};
      }
      return 0;
    case 38:
      if (a[1] >= 4)
        return invalid_call;
      put(a[2], retain(state.targets[a[1]]));
      return state.targets[a[1]] ? 0 : static_cast<int32_t>(0x88760866);
    case 39:
      bind(state.depth, a[1]);
      return 0;
    case 40:
      put(a[1], retain(state.depth));
      return state.depth ? 0 : static_cast<int32_t>(0x88760866);
    case 41:
      scene = true;
      return 0;
    case 42:
      scene = false;
      return 0;
    case 43:
      enqueue_clear(a[3], a[4], real(a[5]), a[6], a[1], a[2]);
      return 0;
    case 44:
      std::memcpy(transforms[a[1]].data(), ptr<void>(a[2]), 64);
      return 0;
    case 45:
      std::memcpy(ptr<void>(a[2]), transforms[a[1]].data(), 64);
      return 0;
    case 47:
      state.viewport = *ptr<Viewport>(a[1]);
      return 0;
    case 48:
      *ptr<Viewport>(a[1]) = state.viewport;
      return 0;
    case 49:
      std::memcpy(material.data(), ptr<void>(a[1]), material.size());
      return 0;
    case 50:
      std::memcpy(ptr<void>(a[1]), material.data(), material.size());
      return 0;
    case 51:
      std::memcpy(lights[a[1]].data(), ptr<void>(a[2]), 104);
      return 0;
    case 52:
      std::memcpy(ptr<void>(a[2]), lights[a[1]].data(), 104);
      return 0;
    case 53:
      light_enable[a[1]] = a[2] != 0;
      return 0;
    case 54:
      put(a[2], light_enable[a[1]]);
      return 0;
    case 55:
      std::memcpy(clip_planes[a[1]].data(), ptr<void>(a[2]), 16);
      return 0;
    case 56:
      std::memcpy(ptr<void>(a[2]), clip_planes[a[1]].data(), 16);
      return 0;
    case 57: {
      if (state.rs.set(a[1], a[2]))
        ++rs_generation;
      return 0;
    }
    case 58: {
      uint32_t val = 0;
      if (state.rs.get(a[1], val))
        put(a[2], val);
      else {
        legacy::RenderState defaults;
        put(a[2], defaults.get(a[1]));
      }
      return 0;
    }
    case 59:
    case 61: {
      uint32_t id = next_id++;
      state_blocks[id] = state;
      retain_state(state_blocks[id]);
      put(c.method == 59 ? a[2] : a[1], make(MGR_GFX_STATEBLOCK, id));
      record_state = false;
      return 0;
    }
    case 60:
      record_state = true;
      return 0;
    case 62:
      std::memcpy(clip_status.data(), ptr<void>(a[1]), 8);
      return 0;
    case 63:
      std::memcpy(ptr<void>(a[1]), clip_status.data(), 8);
      return 0;
    case 64:
      put(a[2], retain(state.textures[sampler_index(a[1])]));
      return 0;
    case 65: {
      auto slot = sampler_index(a[1]);
      bind(state.textures[slot], a[2]);
      refresh_bound_readback(slot);
      return 0;
    }
    case 66:
      if (a[1] >= 8)
        return invalid_call;
      put(a[3], state.stage[a[1]][a[2]]);
      return 0;
    case 67:
      if (a[1] >= 8)
        return invalid_call;
      state.stage[a[1]][a[2]] = a[3];
      return 0;
    case 68: {
      auto i = sampler_index(a[1]);
      uint32_t val = 0;
      if (!state.sampler[i].get(a[2], val)) {
        static const uint32_t defaults[14] = {0, 1, 1, 1, 0, 1, 1,
                                              0, 0, 0, 1, 0, 0, 0};
        if (a[2] >= 14)
          return invalid_call;
        put(a[3], defaults[a[2]]);
      } else
        put(a[3], val);
      return 0;
    }
    case 69: {
      auto slot = sampler_index(a[1]);
      if (state.sampler[slot].set(a[2], a[3]))
        sampler_cache[slot].valid = false;
      return 0;
    }
    case 70:
      put(a[1], 1);
      return 0;
    case 73:
      current_palette = a[1];
      return 0;
    case 74:
      put(a[1], current_palette);
      return 0;
    case 75:
      state.scissor = *ptr<Rect>(a[1]);
      return 0;
    case 76:
      *ptr<Rect>(a[1]) = state.scissor;
      return 0;
    case 77:
      if (a[1])
        return not_available;
      return 0;
    case 78:
      return 0;
    case 79:
      if (real(a[1]) != 0)
        return not_available;
      return 0;
    case 80:
      return 0;
    case 81:
      enqueue_draw(a[1], a[2], a[3], false);
      return 0;
    case 82:
      enqueue_draw(a[1], a[5], a[6], true, int32_t(a[2]));
      return 0;
    case 83: {
      auto prim = legacy::primitive(a[1], a[2]);
      if (!prim.element_count)
        return 0;
      uint32_t vb_bytes = checked_bytes(uint64_t(prim.element_count) * a[4]);
      auto slice = alloc_up(ptr<const void>(a[3]), vb_bytes);
      UpOverride up;
      up.vertex_buffer = std::move(slice.buffer);
      up.vertex_offset = slice.offset;
      up.vertex_stride = a[4];
      up.vertex_data = {ptr<const std::byte>(a[3]), vb_bytes};
      auto old = state.streams[0];
      state.streams[0] = {};
      enqueue_draw(a[1], 0, a[2], false, 0, &up);
      drop(old.shell);
      return 0;
    }
    case 84: {
      VkIndexType idx_type = legacy::index_type(a[6]);
      uint32_t index_size = idx_type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
      auto prim = legacy::primitive(a[1], a[4]);
      if (!prim.element_count)
        return 0;
      uint32_t vb_bytes =
          checked_bytes((uint64_t(a[2]) + a[3]) * a[8]);
      uint32_t ib_bytes =
          checked_bytes(uint64_t(prim.element_count) * index_size);
      auto vb_slice = alloc_up(ptr<const void>(a[7]), vb_bytes);
      auto ib_slice = alloc_up(ptr<const void>(a[5]), ib_bytes);
      UpOverride up;
      up.vertex_buffer = std::move(vb_slice.buffer);
      up.index_buffer = std::move(ib_slice.buffer);
      up.vertex_offset = vb_slice.offset;
      up.vertex_stride = a[8];
      up.index_offset = ib_slice.offset;
      up.index_type = idx_type;
      up.has_index = true;
      auto old_stream = state.streams[0];
      auto old_index = state.index;
      state.streams[0] = {};
      state.index = 0;
      enqueue_draw(a[1], 0, a[4], true, 0, &up);
      drop(old_stream.shell);
      drop(old_index);
      return 0;
    }
    case 86: {
      uint32_t id = next_id++;
      auto dec = std::make_shared<Declaration>();
      auto *e = ptr<legacy::VertexElement>(a[1]);
      for (size_t i = 0; i < 65; ++i) {
        dec->elements.push_back(e[i]);
        if (e[i].stream == 255 && e[i].type == 17)
          break;
      }
      if (dec->elements.back().type != 17)
        return invalid_call;
      dec->shell = make(MGR_GFX_DECLARATION, id);
      declarations[id] = dec;
      put(a[2], dec->shell);
      return 0;
    }
    case 87:
      bind(state.decl, a[1]);
      state.vertex_binding_method = 87;
      return 0;
    case 88:
      put(a[1], retain(state.decl));
      return 0;
    case 89:
      state.fvf = a[1];
      state.vertex_binding_method = 89;
      return 0;
    case 90:
      put(a[1], state.fvf);
      return 0;
    case 91:
    case 106: {
      uint32_t id = next_id++;
      auto s = std::make_shared<Shader>();
      size_t n = bytecode_size(ptr<uint32_t>(a[1]));
      s->raw.assign(ptr<const std::byte>(a[1]), ptr<const std::byte>(a[1]) + n);
      s->normal = cb.shader(s->raw, false);
      s->normal_rgb_policy = specialization_ids(s->normal.spirv).contains(400);
      s->normal_chain_policy = specialization_ids(s->normal.spirv).contains(401);
      s->normal_shadow_clip_policy = specialization_ids(s->normal.spirv).contains(302);
      s->normal_shadow_projection_policy = specialization_ids(s->normal.spirv).contains(303);
      s->normal_shadow_gather_policy = specialization_ids(s->normal.spirv).contains(306);
      const auto normal_specs=specialization_ids(s->normal.spirv);
      for (uint32_t bit=0;bit<6;++bit)
        if (normal_specs.contains(600+bit)) s->normal_post_unit_specs|=uint8_t(1u<<bit);
      for (uint32_t slot=0;slot<16;++slot)
        if (normal_specs.contains(512+slot)) s->normal_alpha_one_slots|=uint16_t(1u<<slot);
      s->is_postprocess_chain = s->normal.debug_label.ends_with(
          "3873a79e238889938de201ebf25692d6b7bbf4d9a2ff894305cb086aa8888504") ||
          s->normal.debug_label.ends_with(
          "803f19d941eb744e5a1f904dd92c3d18eec0dbcb1878ae3e7b61b3c6b50f77a6");
      s->postprocess_had_rgb_half = s->normal.debug_label.ends_with(
          "3873a79e238889938de201ebf25692d6b7bbf4d9a2ff894305cb086aa8888504");
      s->normal_uniform_specs =
          specialization_ids(s->normal.uniform_texture_spirv);
      if (c.method == 91) {
        s->normal_usage = analyze_shader_constants(s->normal.spirv, 0);
        if (!s->normal.ubo_override_spirv.empty()) {
          s->normal_usage = merge_constant_usage(
              s->normal_usage,
              analyze_shader_constants(s->normal.ubo_override_spirv, 0));
          s->vs_overrides.reserve(s->normal.float_defs.size());
          for (const auto &def : s->normal.float_defs)
            s->vs_overrides.push_back({def.index, def.bits});
        }
      } else {
        s->normal_usage = analyze_shader_constants(s->normal.spirv, 1);
        if (!s->normal.uniform_texture_spirv.empty())
          s->normal_usage = merge_constant_usage(
              s->normal_usage,
              analyze_shader_constants(s->normal.uniform_texture_spirv, 1));
        s->is_shadow_receiver = s->normal.debug_label.ends_with(
            "04eb778e43e91e254c37fc13fa796056f08cb57be96b2fd5ba7621585fc28bcb");
      }
      s->shell =
          make(c.method == 91 ? MGR_GFX_VERTEXSHADER : MGR_GFX_PIXELSHADER, id);
      shaders[id] = s;
      put(a[2], s->shell);
      return 0;
    }
    case 92:
      bind(state.vs, a[1]);
      return 0;
    case 93:
      put(a[1], retain(state.vs));
      return 0;
    case 107:
      bind(state.ps, a[1]);
      return 0;
    case 108:
      put(a[1], retain(state.ps));
      return 0;
    case 94:
    case 95:
    case 96:
    case 97:
    case 98:
    case 99:
    case 109:
    case 110:
    case 111:
    case 112:
    case 113:
    case 114: {
      bool pixel = c.method >= 109;
      uint32_t relative = c.method - (pixel ? 109 : 94), start_register = a[1],
               count = a[3];
      bool get = relative & 1;
      auto &constants = pixel ? state.pc : state.vc;
      if (relative < 2) {
        if (start_register > 256 || count > 256 - start_register)
          return invalid_call;
        void *data = constants.c.data() + start_register;
        if (get)
          std::memcpy(ptr<void>(a[2]), data, count * 16);
        else
          std::memcpy(data, ptr<void>(a[2]), count * 16);
      } else if (relative < 4) {
        if (start_register > 16 || count > 16 - start_register)
          return invalid_call;
        void *data = constants.i.data() + start_register;
        if (get)
          std::memcpy(ptr<void>(a[2]), data, count * 16);
        else
          std::memcpy(data, ptr<void>(a[2]), count * 16);
      } else {
        if (start_register > 16 || count > 16 - start_register)
          return invalid_call;
        for (uint32_t i = 0; i < count; ++i)
          if (get)
            put(a[2] + i * 4, constants.b[start_register + i][0]);
          else
            constants.b[start_register + i][0] = ptr<uint32_t>(a[2])[i] != 0;
      }
      return 0;
    }
    case 100:
      if (a[1] >= 16)
        return invalid_call;
      bind(state.streams[a[1]].shell, a[2]);
      state.streams[a[1]].offset = a[3];
      state.streams[a[1]].stride = a[4];
      return 0;
    case 101:
      if (a[1] >= 16)
        return invalid_call;
      put(a[2], retain(state.streams[a[1]].shell));
      put(a[3], state.streams[a[1]].offset);
      put(a[4], state.streams[a[1]].stride);
      return 0;
    case 102:
      if (a[1] >= 16)
        return invalid_call;
      state.streams[a[1]].frequency = a[2];
      return 0;
    case 103:
      if (a[1] >= 16)
        return invalid_call;
      put(a[2], state.streams[a[1]].frequency);
      return 0;
    case 104:
      bind(state.index, a[1]);
      return 0;
    case 105:
      put(a[1], retain(state.index));
      return 0;
    case 118: {
      if (a[1] != 8 && a[1] != 9)
        return not_available;
      if (a[1] == 9 && !d.caps.occlusion_precise)
        return not_available;
      if (a[2]) {
        uint32_t id = next_id++;
        queries[id] = {a[1], false, false, {}};
        put(a[2], make(MGR_GFX_QUERY, id));
      }
      return 0;
    }
    default:
      return invalid_call;
    }
  }
int32_t NativeGameRenderer::Impl::resource(MgrGraphicsCall &c) {
    auto *a = c.args;
    uint32_t id = object_id(a[0]);
    if (c.method == 3 && c.kind != MGR_GFX_VERTEXSHADER &&
        c.kind != MGR_GFX_PIXELSHADER && c.kind != MGR_GFX_DECLARATION &&
        c.kind != MGR_GFX_SWAPCHAIN) {
      put(a[1], retain(device_shell));
      return 0;
    }
    if (c.kind == MGR_GFX_VERTEXSHADER || c.kind == MGR_GFX_PIXELSHADER) {
      auto s = shaders.at(id);
      if (c.method == 3) {
        put(a[1], retain(device_shell));
        return 0;
      }
      if (c.method == 4) {
        uint32_t *size = ptr<uint32_t>(a[2]);
        if (a[1]) {
          if (*size < s->raw.size())
            return invalid_call;
          std::memcpy(ptr<void>(a[1]), s->raw.data(), s->raw.size());
        }
        *size = s->raw.size();
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_DECLARATION) {
      auto dec = declarations.at(id);
      if (c.method == 3) {
        put(a[1], retain(device_shell));
        return 0;
      }
      if (c.method == 4) {
        auto *count = ptr<uint32_t>(a[2]);
        if (a[1]) {
          if (*count < dec->elements.size())
            return invalid_call;
          std::memcpy(ptr<void>(a[1]), dec->elements.data(),
                      dec->elements.size() * 8);
        }
        *count = dec->elements.size();
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_STATEBLOCK) {
      if (c.method == 4) {
        drop_state(state_blocks[id]);
        state_blocks[id] = state;
        retain_state(state_blocks[id]);
        return 0;
      }
      if (c.method == 5) {
        auto replacement = state_blocks.at(id);
        retain_state(replacement);
        drop_state(state);
        state = std::move(replacement);
        refresh_bound_readbacks();
        ++rs_generation;
        invalidate_sampler_cache();
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_QUERY) {
      auto &q = queries.at(id);
      if (c.method == 4)
        return q.type;
      if (c.method == 5)
        return 4;
      if (c.method == 6) {
        if (q.type == 9) {
          if (a[1] == 2) { // D3DISSUE_BEGIN
            if (q.active || active_occlusion)
              return invalid_call;
            resolve_bound_readbacks();
            auto version = std::make_shared<QueryVersion>();
            version->device = &d;
            q.version = version;
            q.ended = false;
            q.active = true;
            active_occlusion = id;
            FrameOp op;
            op.kind = FrameOp::QueryBeginKind;
            op.query = std::move(version);
            frame.push_back(std::move(op));
            return 0;
          }
          if (a[1] == 1) { // D3DISSUE_END
            if (!q.active || active_occlusion != id)
              return invalid_call;
            FrameOp op;
            op.kind = FrameOp::QueryEndKind;
            op.query = q.version;
            frame.push_back(std::move(op));
            q.active = false;
            q.ended = true;
            active_occlusion = 0;
            return 0;
          }
          return invalid_call;
        }
        if (a[1] == 1) {
          if (active_occlusion)
            return invalid_call;
          auto version = std::make_shared<QueryVersion>();
          version->device = &d;
          q.version = version;
          FrameOp op;
          op.kind = FrameOp::EventEndKind;
          op.query = std::move(version);
          frame.push_back(std::move(op));
          q.ended = true;
        } else {
          return invalid_call;
        }
        return 0;
      }
      if (c.method == 7) {
        if (!q.ended)
          return 1;
        if (q.type == 9) {
          if (!q.version)
            return 1;
          if (!q.version->submitted) {
            if (!(a[3] & 1) || active_occlusion)
              return 1;
            flush(0, "occlusion_getdata_flush");
          }
          if (!q.version->submitted)
            return 1;
          if(q.version->counter_pool && (q.version->counter_draws || !q.version->used) &&
              !renderer.submission_complete(q.version->submission_sequence))
            return 1;
          uint64_t samples = 0;
          if (q.version->used) {
            std::vector<std::array<uint64_t, 2>> data(q.version->used);
            VkResult status = d.vk.GetQueryPoolResults(
                d.handle, q.version->pool, q.version->first_query, q.version->used,
                data.size() * sizeof(data[0]), data.data(), sizeof(data[0]),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (status == VK_NOT_READY)
              return 1;
            check(status, "vkGetQueryPoolResults(occlusion)");
            for (auto &result : data) {
              if (!result[1])
                return 1;
              samples = std::min<uint64_t>(UINT32_MAX, samples + result[0]);
            }
          }
          if(q.version->counter_draws) {
            std::array<uint32_t,query_counter_banks> counts{};
            q.version->counter_pool->buffer.read(uint64_t(q.version->counter_slot)*sizeof(uint32_t),
                                               std::as_writable_bytes(std::span(counts)));
            for(uint32_t count : counts)samples=std::min<uint64_t>(UINT32_MAX,samples+count);
          }
          if (a[1]) {
            if (a[2] < 4)
              return invalid_call;
            put(a[1], uint32_t(samples));
          }
          return 0;
        }
        if (!q.version)
          return 1;
        if (!q.version->submitted) {
          if (!(a[3] & 1) || active_occlusion)
            return 1;
          flush(0, "event_getdata_flush");
        }
        if (!q.version->submitted ||
            !renderer.submission_complete(q.version->submission_sequence))
          return 1;
        if (a[1]) {
          if (a[2] < 4)
            return invalid_call;
          put(a[1], 1);
        }
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_SWAPCHAIN) {
      if (c.method == 3) {
        present();
        return 0;
      }
      if (c.method == 5) {
        put(a[3], retain(back_surface));
        return 0;
      }
      if (c.method == 8) {
        put(a[1], retain(device_shell));
        return 0;
      }
      if (c.method == 9) {
        *ptr<PresentParameters>(a[1]) = pp;
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_VERTEXBUFFER || c.kind == MGR_GFX_INDEXBUFFER) {
      auto b = buffers.at(id);
      if (c.method == 7 || c.method == 8)
        return 0;
      if (c.method == 9)
        return 0;
      if (c.method == 10)
        return c.kind == MGR_GFX_VERTEXBUFFER ? 6 : 7;
      if (c.method == 11) {
        uint32_t n = a[2] ? a[2] : b->size - a[1];
        if (a[1] > b->size || n > b->size - a[1])
          return invalid_call;
        put(a[3], b->low + a[1]);
        return 0;
      }
      if (c.method == 12) {
        b->dirty = true;
        return 0;
      }
      if (c.method == 13) {
        BufferDesc value{b->format, c.kind == MGR_GFX_VERTEXBUFFER ? 6u : 7u,
                         b->usage,  b->pool,
                         b->size,   b->fvf};
        std::memcpy(ptr<void>(a[1]), &value,
                    c.kind == MGR_GFX_VERTEXBUFFER ? 24 : 20);
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_SURFACE) {
      auto s = surfaces.at(id);
      if (c.method == 7 || c.method == 8 || c.method == 9)
        return 0;
      if (c.method == 10)
        return 1;
      if (c.method == 11) {
        if (!s->parent_shell)
          return static_cast<int32_t>(0x80004002);
        put(a[2], retain(s->parent_shell));
        return 0;
      }
      if (c.method == 12) {
        *ptr<SurfaceDesc>(a[1]) = desc(s);
        return 0;
      }
      if (c.method == 13) {
        lock_level(s->texture, s->level, s->face, a[1], a[2], a[3]);
        return 0;
      }
      if (c.method == 14) {
        unlock_level(s->texture, s->level, s->face);
        return 0;
      }
      return invalid_call;
    }
    if (c.kind == MGR_GFX_TEXTURE || c.kind == MGR_GFX_CUBE) {
      auto t = textures.at(id);
      if (c.method == 7 || c.method == 8 || c.method == 9 || c.method == 11 ||
          c.method == 12)
        return 0;
      if (c.method == 10)
        return c.kind == MGR_GFX_TEXTURE ? 3 : 5;
      if (c.method == 13)
        return t->levels;
      if (c.method == 14)
        return 0;
      if (c.method == 15)
        return 2;
      if (c.method == 17) {
        if (a[1] >= t->levels)
          return invalid_call;
        SurfaceDesc desc{t->format,
                         1,
                         t->usage,
                         t->pool,
                         0,
                         0,
                         std::max(1u, t->width >> a[1]),
                         std::max(1u, t->height >> a[1])};
        *ptr<SurfaceDesc>(a[2]) = desc;
        return 0;
      }
      if (c.method == 18) {
        uint32_t face = c.kind == MGR_GFX_CUBE ? a[1] : 0,
                 level = c.kind == MGR_GFX_CUBE ? a[2] : a[1],
                 out = c.kind == MGR_GFX_CUBE ? a[3] : a[2];
        put(out, new_surface(t, level, face));
        return 0;
      }
      if (c.method == 19) {
        if (c.kind == MGR_GFX_CUBE)
          lock_level(t, a[2], a[1], a[3], a[4], a[5]);
        else
          lock_level(t, a[1], 0, a[2], a[3], a[4]);
        return 0;
      }
      if (c.method == 20) {
        if (c.kind == MGR_GFX_CUBE)
          unlock_level(t, a[2], a[1]);
        else
          unlock_level(t, a[1], 0);
        return 0;
      }
      if (c.method == 21) {
        t->dirty = true;
        return 0;
      }
      return invalid_call;
    }
    return invalid_call;
  }
NativeGameRenderer::NativeGameRenderer(Device &d, GameCallbacks cb)
    : impl_(std::make_unique<Impl>(d, std::move(cb))) {}
NativeGameRenderer::~NativeGameRenderer() = default;
int32_t NativeGameRenderer::dispatch(MgrGraphicsCall &c) {
  std::lock_guard guard(impl_->mutex);
  // Never enqueue or replay graphics work once recording/submission failed.
  // Scalar getters retain their ABI; all device HRESULT operations, including
  // TestCooperativeLevel and Reset, fail until this renderer is recreated.
  if (impl_->fatal_flush &&
      ((c.kind == MGR_GFX_DEVICE && c.method != 4 && c.method != 12 &&
        c.method != 15 && c.method != 80) ||
       (c.kind == MGR_GFX_D3D9 && c.method == 16) ||
       (c.kind == MGR_GFX_QUERY && (c.method == 6 || c.method == 7)) ||
       (c.kind == MGR_GFX_SWAPCHAIN && c.method == 3))) {
    c.result = device_lost;
    return c.result;
  }
  try {
    impl_->poll_profile_request();
    Impl::ApiTimer api_timer(*impl_, c);
    int32_t result = c.kind == MGR_GFX_D3D9     ? impl_->direct3d(c)
                     : c.kind == MGR_GFX_DEVICE ? impl_->device(c)
                                                : impl_->resource(c);
    if (result < 0)
      std::fprintf(stderr,
                   "[MGR Vulkan] unsupported kind=%u method=%u result=%08x "
                   "args=%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
                   c.kind, c.method, uint32_t(result), c.args[0], c.args[1],
                   c.args[2], c.args[3], c.args[4], c.args[5], c.args[6]);
    c.result = result;
    return result;
  } catch (const std::exception &e) {
    std::fprintf(stderr,
                 "[MGR Vulkan] failure kind=%u method=%u "
                 "args=%08x,%08x,%08x,%08x,%08x,%08x,%08x: %s\n",
                 c.kind, c.method, c.args[0], c.args[1], c.args[2], c.args[3],
                 c.args[4], c.args[5], c.args[6], e.what());
    if (c.kind == MGR_GFX_DEVICE &&
        (c.method == 17 || (c.method >= 81 && c.method <= 84))) {
      std::fprintf(stderr, "[MGR Vulkan] failing draw states:");
      impl_->state.rs.for_each([](uint32_t st, uint32_t val) {
        std::fprintf(stderr, " %u=%08x", st, val);
      });
      std::fprintf(stderr, "\n");
    }
    c.result = impl_->fatal_flush ? device_lost : invalid_call;
    return c.result;
  }
}
void NativeGameRenderer::release(uint32_t kind, uint32_t id) {
  std::lock_guard guard(impl_->mutex); // Bound/device state keeps logical
                                       // resources alive until safe retirement.
  impl_->release_resource(kind, id);
}
uint32_t NativeGameRenderer::width() const { return impl_->width; }
uint32_t NativeGameRenderer::height() const { return impl_->height; }
} // namespace mgr::vulkan
