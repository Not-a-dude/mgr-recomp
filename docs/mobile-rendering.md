# Our mobile rendering constraints

These are project engineering rules, written for our Vulkan backend. Vendor
manuals are obtained separately and are not reproduced here.

- Preserve the required native game/UI canvas and verify actual output.
- Group compatible attachment operations to avoid unnecessary external-memory
  traffic. Prefer CLEAR/DONT_CARE when earlier contents are genuinely unused.
- Keep images optimally tiled. Introduce mutable formats only with a reviewed
  format/view contract; do not accidentally disable compression.
- Preserve early depth testing and consistent depth ordering. Discard, fragment
  depth writes and depth-state changes need explicit review.
- Use FP16 only where precision and coverage permit. Coordinates, alpha/depth
  sensitivity and register pressure require measurement, not blanket conversion.
- Keep CPU recording and GPU waits distinct in profiling. A render-graph GMEM
  estimate is not an observation of hardware execution.
- Compare the same camera/workload with effective controls and clocks recorded.
  Instrumented/capture runs are separate from clean performance acceptance.
- On the target Turnip stack, use `passes` profiling; do not issue `ops`.

The project target is at least 30 FPS at native 1600×720. This target does not
establish that a current or exported build achieves it.
