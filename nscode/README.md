# NSCode

Applications and developer tools written in Nanoscript:

- **`ns_cook/`** — cross-platform GPU texture cooker used by `ns cook` and `ns build` (BC in-tool; ASTC via Xcode textureconverter or astcenc). See [ns_cook/README.md](ns_cook/README.md).
- **`ns_font/`** — BMFont MSDF/SDF/PSDF/MTSDF font atlas generator with GPU compute acceleration and lossless PNG/WebP encoding. See [ns_font/README.md](ns_font/README.md).
- **[`ns_gen/`](ns_gen/README.md)** edits GNM Body v4 characters with the compact dark inspector, previews 34 GPU-skinned animations and exports rigged GLB on WASM and native desktops.
- **`ns_lens/`** — a perspective treemap code atlas with distance LOD, bounded
  source streaming and a focused editor. See `ns_lens/README.md`.
- **`ns_os/`** — a bare-metal AArch64 operating system written in Nanoscript
  with a macOS Hypervisor.framework VMM. See [ns_os/README.md](ns_os/README.md).
- **[ns_relay/](ns_relay/README.md)** provides in-memory signaling, STUN and room-scoped relaying for 2–8 player games, with an [anonymous traffic dashboard](https://relay.liamlangli.com/).
- **`ns_vision/`** — a live desktop window dome, built-in `ns_cpu` application
  runner (`.nsc`, `.ns`, `ns.mod`, and Git repositories), and WASM personal
  space, written in Nanoscript.
