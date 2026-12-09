#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace mgr::vulkan {

// Use actual immutable GPU allocation/version identity, never a mutable texture
// handle. Complete accesses must include aliases, or that operation is a barrier.
using CopyPlanResource = uint64_t;

struct RecordedCopyAccess {
  enum class Kind { Unknown, Access, Copy, Query, Barrier };
  Kind kind = Kind::Unknown;
  bool accesses_complete = false;
  std::vector<CopyPlanResource> reads, writes;

  // Copy contributes its source read and destination write implicitly. The
  // caller must prove these conditions from actual image/region/version data.
  CopyPlanResource source = 0, destination = 0;
  bool destination_full_physical_image = false;
  uint32_t destination_mip = std::numeric_limits<uint32_t>::max();
  uint32_t destination_layer = std::numeric_limits<uint32_t>::max();
  uint32_t destination_mip_count = 0, destination_layer_count = 0;
  bool compatible_color_copy = false;
  bool resources_proven_non_aliasing = false;
  bool copy_has_other_effects = true;
};

namespace dead_copy_detail {
inline bool contains(std::span<const CopyPlanResource> resources,
                     CopyPlanResource resource) {
  return std::find(resources.begin(), resources.end(), resource) !=
         resources.end();
}

inline bool barrier(const RecordedCopyAccess &op) {
  using Kind = RecordedCopyAccess::Kind;
  if (!op.accesses_complete ||
      (op.kind != Kind::Access && op.kind != Kind::Copy))
    return true;
  if (contains(op.reads, 0) || contains(op.writes, 0))
    return true;
  // Unproved aliases or additional effects may be externally observable even
  // when the supplied numerical resource IDs differ. Do not scan past them.
  return op.kind == Kind::Copy &&
         (!op.source || !op.destination ||
          op.source == op.destination ||
          !op.resources_proven_non_aliasing || op.copy_has_other_effects);
}

inline bool full_color_copy(const RecordedCopyAccess &op) {
  return !barrier(op) && op.kind == RecordedCopyAccess::Kind::Copy &&
         op.source != op.destination &&
         op.destination_full_physical_image && op.destination_mip == 0 &&
         op.destination_layer == 0 && op.destination_mip_count == 1 &&
         op.destination_layer_count == 1 && op.compatible_color_copy &&
         std::all_of(op.reads.begin(), op.reads.end(),
                     [&](auto resource) { return resource == op.source; }) &&
         std::all_of(op.writes.begin(), op.writes.end(),
                     [&](auto resource) { return resource == op.destination; });
}

inline bool reads(const RecordedCopyAccess &op, CopyPlanResource resource) {
  return contains(op.reads, resource) ||
         (op.kind == RecordedCopyAccess::Kind::Copy && op.source == resource);
}

inline bool writes(const RecordedCopyAccess &op, CopyPlanResource resource) {
  return contains(op.writes, resource) ||
         (op.kind == RecordedCopyAccess::Kind::Copy &&
          op.destination == resource);
}
} // namespace dead_copy_detail

// Returns sorted indices of complete copies whose entire destination is
// overwritten by a later proven complete copy before any read. Retains final
// output and never reorders operations. Metadata, GPU and lifetimes are untouched.
// Queries and unknown accesses are deliberate conservative barriers.
inline std::vector<size_t>
plan_dead_color_copies(std::span<const RecordedCopyAccess> operations) {
  std::vector<size_t> dead;
  for (size_t i = 0; i < operations.size(); ++i) {
    const auto &candidate = operations[i];
    if (!dead_copy_detail::full_color_copy(candidate))
      continue;
    auto destination = candidate.destination;
    for (size_t next = i + 1; next < operations.size(); ++next) {
      const auto &op = operations[next];
      // Reads precede overwrite proofs: self-copy or a sample of the old
      // destination makes that old value observable even on a full write.
      if (dead_copy_detail::barrier(op) ||
          dead_copy_detail::reads(op, destination))
        break;
      if (!dead_copy_detail::writes(op, destination))
        continue;
      if (dead_copy_detail::full_color_copy(op) &&
          op.destination == destination)
        dead.push_back(i);
      // Any partial/unknown write blocks this simple proof; do not reason
      // about unions of regions, clear values, blending or subresources here.
      break;
    }
  }
  return dead;
}

} // namespace mgr::vulkan
