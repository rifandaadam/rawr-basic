# raw_hotpx — NOTICE

Part of Rawr and distributed with it under **GPL-3.0-only** (see the repository
root `LICENSE` and `NOTICE`).

The algorithm in `native/shader_common/shaders/raw_hotpx.glsl` and
`src/HotPixelCpu.cpp` is adapted from the **vkdt** `hotpx` module
(<https://github.com/hanatos/vkdt>, `src/pipe/modules/hotpx`), including the
noise-profile outlier detection, trimmed per-block statistics and cross-colour
neighbour confirmation contributed in PR #329
(<https://github.com/hanatos/vkdt/pull/329>). vkdt is Copyright (c) 2019
Johannes Hanika and contributors, licensed BSD-2-Clause (see
`THIRD_PARTY_NOTICES.md`). Rawr's adaptations: Bayer 0..3 CFA codes, per-channel
Camera2 noise profile, CPU reference for the Renderer path and Android Vulkan
integrations.

Full third-party notices are in the repository root `THIRD_PARTY_NOTICES.md`.
