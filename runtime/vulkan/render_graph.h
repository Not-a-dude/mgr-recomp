#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mgr::vulkan {

// IDs are logical image/subresource identities, never raw Vulkan handles.
using AttachmentId = uint32_t;
inline constexpr AttachmentId unused_attachment = VK_ATTACHMENT_UNUSED;

enum class ReadKind { InputAttachment, SampledTexture };
struct AttachmentRead { AttachmentId attachment; ReadKind kind; };
struct Attachment {
  std::string name;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
  uint32_t width = 0, height = 0;
  VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  VkAttachmentLoadOp stencil_load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  VkAttachmentStoreOp stencil_store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  VkImageLayout initial_layout = VK_IMAGE_LAYOUT_UNDEFINED;
  // UNDEFINED means infer an attachment-optimal layout when not externally used.
  VkImageLayout final_layout = VK_IMAGE_LAYOUT_UNDEFINED;
  bool external_input = false, external_output = false;
  // Nonzero IDs mean potentially overlapping bound memory. Conservative version
  // refuses to merge their uses; it does not try to exploit image aliasing.
  uint32_t alias_group = 0;
};
struct DepthBehavior {
  bool test = true, write = true;
  VkCompareOp compare = VK_COMPARE_OP_LESS_OR_EQUAL;
  bool fragment_discard = false;
  bool fragment_depth_output = false;
  bool stencil_write = false;
};
struct Pass {
  std::string name;
  std::vector<AttachmentId> colors;
  // Empty or exactly colors.size(); unused_attachment for unresolved slots.
  std::vector<AttachmentId> resolves;
  std::optional<AttachmentId> depth;
  bool depth_read_only = false;
  DepthBehavior depth_behavior;
  std::vector<AttachmentRead> reads;
  std::optional<VkSampleCountFlagBits> multisampled_to_single;
};
struct PlannerOptions {
  // This is a tuning hint, not a queried or guaranteed hardware GMEM size.
  uint64_t gmem_budget_hint_bytes = 0;
  uint32_t tile_width_hint = 32, tile_height_hint = 32;
  uint32_t maximum_subpasses = 32;
  // Caller supplies image barriers before each group, including attachment
  // load/store hazards, and applies PlannedBarrier entries between groups.
  // Initial attachment layouts must already match their first subpass use
  // (or be UNDEFINED to discard). Omit redundant incoming dependencies and
  // use precise outgoing scopes for automatic final transitions. Final shader
  // layouts cover graphics shader consumers; other consumers still require
  // the caller's explicit barrier. Default keeps unknown external users safe.
  bool explicit_attachment_barriers = false;
};
struct LrzAssessment {
  bool candidate = false;
  std::string reason;
};
struct SubpassPlan {
  uint32_t source_pass = 0;
  std::vector<VkAttachmentReference2> colors, resolves, inputs;
  std::optional<VkAttachmentReference2> depth;
  std::vector<uint32_t> preserve;
  LrzAssessment lrz;
  std::optional<VkSampleCountFlagBits> multisampled_to_single;
};
struct RenderPassPlan {
  uint32_t width = 0, height = 0;
  std::vector<AttachmentId> attachment_ids;
  std::vector<VkAttachmentDescription2> attachments;
  std::vector<SubpassPlan> subpasses;
  std::vector<VkSubpassDependency2> dependencies;
  // Eligible for TRANSIENT_ATTACHMENT and lazy memory only if the image's
  // complete lifetime is this renderpass and no content escapes it.
  std::vector<AttachmentId> transient_attachments;
  uint64_t estimated_tile_bytes = 0;
  bool exceeds_gmem_hint = false;
  uint32_t fdm_attachment = VK_ATTACHMENT_UNUSED;
};
struct PlannedBarrier {
  AttachmentId attachment = 0;
  uint32_t before_pass = 0;
  VkImageLayout old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImageLayout new_layout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkPipelineStageFlags src_stage = 0, dst_stage = 0;
  VkAccessFlags src_access = 0, dst_access = 0;
  // True for different images sharing an explicit alias group. Caller must
  // issue a VkMemoryBarrier as well as any required per-image layout barrier.
  bool alias_memory_barrier = false;
};
struct RenderGraphPlan {
  std::vector<RenderPassPlan> groups;
  std::vector<PlannedBarrier> barriers;
  std::vector<std::string> diagnostics;
};

// Throws std::invalid_argument for unsupported/unsafe input. Pass/draw order is
// never changed. This is a whole-graph offline planner, not a game frame capture.
RenderGraphPlan compile_render_graph(const std::vector<Attachment> &attachments,
                                    const std::vector<Pass> &passes,
                                    const PlannerOptions &options = {});
VkResult create_render_pass(VkDevice device, PFN_vkCreateRenderPass2 create,
                            const RenderPassPlan &plan, VkRenderPass *result,
                            const VkAllocationCallbacks *allocator = nullptr);
// Caller must enable VK_QCOM_render_pass_shader_resolve. Only the final
// input-copy subpass is flagged; no following subpass may depend on it.
VkResult create_render_pass(VkDevice device, PFN_vkCreateRenderPass2 create,
                            const RenderPassPlan &plan, VkRenderPass *result,
                            bool final_shader_resolve,
                            const VkAllocationCallbacks *allocator = nullptr);
// Estimated uncompressed attachment bytes per sample, including stencil/padding.
// Unsupported/block-compressed attachment formats throw instead of guessing.
uint32_t attachment_bytes_per_sample(VkFormat format);

} // namespace mgr::vulkan
