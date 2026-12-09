#include "dead_copy_plan.h"

#include <cassert>
#include <iostream>
#include <utility>

using namespace mgr::vulkan;
using Op = RecordedCopyAccess;

namespace {
Op copy(CopyPlanResource source, CopyPlanResource destination) {
  Op op;
  op.kind = Op::Kind::Copy;
  op.accesses_complete = true;
  op.source = source;
  op.destination = destination;
  op.destination_full_physical_image = true;
  op.destination_mip = 0;
  op.destination_layer = 0;
  op.destination_mip_count = op.destination_layer_count = 1;
  op.compatible_color_copy = true;
  op.resources_proven_non_aliasing = true;
  op.copy_has_other_effects = false;
  return op;
}
Op access(std::vector<CopyPlanResource> reads = {},
          std::vector<CopyPlanResource> writes = {}) {
  Op op;
  op.kind = Op::Kind::Access;
  op.accesses_complete = true;
  op.reads = std::move(reads);
  op.writes = std::move(writes);
  return op;
}
void expect(std::vector<Op> operations, std::vector<size_t> dead) {
  assert(plan_dead_color_copies(operations) == dead);
}
} // namespace

int main() {
  // Full repeated copy chain: only the final externally visible value survives.
  expect({copy(1, 9), copy(2, 9), copy(3, 9)}, {0, 1});
  expect({copy(1, 9)}, {});
  expect({}, {});
  // An intervening sampler/attachment LOAD, blending read or copy source makes
  // the earlier value observable. This also covers read-before-write ordering.
  expect({copy(1, 9), access({9}), copy(2, 9)}, {});
  expect({copy(1, 9), access({9}, {9}), copy(2, 9)}, {});
  expect({copy(1, 9), copy(9, 8), copy(2, 9)}, {});
  expect({copy(1, 9), copy(9, 9), copy(2, 9)}, {});
  // Partial write and a generic write cannot establish full replacement.
  auto partial = copy(2, 9);
  partial.destination_full_physical_image = false;
  expect({copy(1, 9), partial, copy(3, 9)}, {});
  expect({copy(1, 9), access({}, {9}), copy(3, 9)}, {});
  // Unrelated resources do not block proof. Distinct immutable GPU versions are
  // distinct keys even when they originated from one application texture handle.
  expect({copy(1, 9), access({7}, {8}), copy(2, 9)}, {0});
  expect({copy(1, 9), access({10}, {10}), copy(2, 9)}, {0});
  expect({copy(1, 9), copy(2, 10)}, {});
  expect({copy(1, 9), copy(2, 10), copy(3, 9), copy(4, 10)}, {0, 1});
  // Unknown/query/explicit barriers preserve copies on either side.
  for (auto kind : {Op::Kind::Unknown, Op::Kind::Query, Op::Kind::Barrier}) {
    auto boundary = access();
    boundary.kind = kind;
    expect({copy(1, 9), boundary, copy(2, 9)}, {});
  }
  auto incomplete = access();
  incomplete.accesses_complete = false;
  expect({copy(1, 9), incomplete, copy(2, 9)}, {});
  expect({copy(1, 9), access({0}), copy(2, 9)}, {});
  // Every proof condition must be supplied; unsafe source copies and unsafe
  // overwriters are both rejected. Unsafe aliases/effects also stop the scan.
  for (int mode = 0; mode < 11; ++mode) {
    auto unsafe = copy(1, 9);
    switch (mode) {
    case 0: unsafe.accesses_complete = false; break;
    case 1: unsafe.source = 0; break;
    case 2: unsafe.resources_proven_non_aliasing = false; break;
    case 3: unsafe.copy_has_other_effects = true; break;
    case 4: unsafe.destination_full_physical_image = false; break;
    case 5: unsafe.destination_mip = 1; break;
    case 6: unsafe.destination_layer = 1; break;
    case 7: unsafe.compatible_color_copy = false; break;
    case 8: unsafe.writes.push_back(17); break;
    case 9: unsafe.destination_mip_count = 2; break;
    case 10: unsafe.destination_layer_count = 2; break;
    }
    expect({unsafe, copy(2, 9)}, {});
    expect({copy(2, 9), unsafe}, {});
  }
  auto aliases = copy(3, 7);
  aliases.resources_proven_non_aliasing = false;
  expect({copy(1, 9), aliases, copy(2, 9)}, {});
  expect({copy(1, 9), copy(7, 7), copy(2, 9)}, {});
  // A later copy that also reads the destination cannot replace its old value.
  auto read_write = copy(2, 9);
  read_write.reads.push_back(9);
  expect({copy(1, 9), read_write}, {});
  // The planner is repeatable and leaves supplied operation metadata untouched.
  const std::vector<Op> stable{copy(1, 9), copy(2, 9)};
  assert(plan_dead_color_copies(stable) == std::vector<size_t>{0});
  assert(plan_dead_color_copies(stable) == std::vector<size_t>{0});
  assert(stable[0].destination == 9 && stable[1].source == 2);
  std::cout << "Dead color-copy planner: chain/read/write/alias/barrier/version proofs PASS\n";
}
