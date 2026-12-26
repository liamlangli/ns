# ns_vision performance guidance

- Maintain a baseline frame rate of at least 90 FPS across all scenes and view
  angles (including looking toward the sun, dense foliage, and wide FOVs).
- Keep full-screen fragment shaders lightweight: hoist frame-uniform work
  (such as sun projection and cloud occlusion) to the CPU once per frame,
  prefer analytic math and native GPU intrinsics over extra procedural noise
  octaves, and early-out unused regions (such as clear sky or off-bounds
  effects).
