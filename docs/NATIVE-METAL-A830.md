<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# NativeMetal A830 (BapiGso PR #93) integration notes

`userland/nativemetal` is the unmodified source of [UniXNU/NativeMetal PR #93](https://github.com/UniXNU/NativeMetal/pull/93)
(`BapiGso:feat/a830`, commit `df29d2109623b82307a6229b786ccaa94a845273`): the A8XX PM4 emitter, the direct
transport for this repository's `Sm8750Gpu` ABI v2 (`Sm8750Gpu` kext unchanged), the A830 Linux RAM lab and
`nm-gpubench`.

## How this repository builds it

`tools/build native-metal` compiles this tree into one arm64e `NativeAdrenoMetal` MH_BUNDLE executable, and
`tools/build graphics` (also used by `desktop` and `bundle`) seals it into the installed
`NativeAdrenoMetal.bundle` (principal class `NativeAdrenoMetalDevice`):

- `cpp/air-to-nir` (AIR -> NIR -> IR3) is compiled against static compiler archives from the Mesa
  `85fda3b36405bcaea8bffc64aa4f2651dc90770d` pin in `pins/native-metal.lock.toml`. The repository's Turnip Mesa
  pin (`5595ee94`) is a different ABI and is not used for this compiler.
- `rust/native-metal-v2-ffi` (`metal-plan` + `backend-xnu-adreno`) is built for the arm64e target with the
  same nightly toolchain and custom target spec as the legacy Metal bridge (`pins/metal2vulkan.lock.toml`).
- `cpp/pm4-a740` is compiled with `NM_PM4_ENABLE_A8XX=1`, and `objc/NativeAdrenoMetalV2` is linked with the
  generated objects and Mesa/Metal system frameworks, with no Vulkan, metal2vulkan, Turnip or LLVM runtime.
- The direct transport uses the existing `NativeAdrenoABI.h` ABI v2 methods 1-16 and the `'FNC1'` v2 fence
  page; no kernel/driver change is required. If a future kernel serves a tunnel ABI, the same backend still
  selects tunnel methods 17-21 when the kernel advertises them.
- `tools/build-support/desktop.py` places the `NativeAdrenoMetal.publish` marker beside the bundle under
  `System/Library/Extensions`; NativeAdrenoMetalV2 refuses to publish a device without that opt-in marker.

`tools/native-metal/preflight.py` checks the vendored source, the pinned Mesa/source identities and the ABI v2
headers before a build is attempted. `userland/nativemetal/tools/nm-gpubench` can load the built bundle with
`--bundle PATH` for A/B runs without replacing the system plugin.

The legacy translation stack (`tools/build metal` + `turnip`, and their standalone targets) remains available for
comparison, but `graphics` and `desktop` now build and install this NativeMetal A830 bundle.
