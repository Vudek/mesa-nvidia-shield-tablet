# Mesa for NVIDIA SHIELD Tablet (Tegra K1 / GK20A)

This repository is a Mesa 26.3.1 source tree with additional patches for the
NVIDIA Tegra K1 (GK20A) GPU used on the NVIDIA SHIELD Tablet (`wx_na_wf`).
The changes focus on the Nouveau/NVC0 Gallium driver and the Tegra/GR3D
display integration needed for a usable ARMv7 X11 desktop.

## What is included

- Nouveau/NVC0 buffer, staging, fence, query, state and transfer improvements
  for non-coherent GK20A memory.
- Tegra display/scanout helpers for importing and presenting buffers on the
  Tegra DRM device, including block-linear/YUV paths.
- Mesa state-tracker and main-buffer optimizations for the ARMv7 Tegra user
  space.
- Vendored Rust crates under `offline-crates/` for offline builds.

## Building

Mesa uses Meson. A typical ARMv7 cross build enables the Nouveau and Tegra
Gallium drivers and the X11/Wayland platforms, for example with the options
`-Dgallium-drivers=nouveau,tegra -Dvulkan-drivers=nouveau`. See the upstream
Mesa documentation in `docs/` for the full build and dependency requirements.

Use `-Dbuildtype=release` (or add `-Db_ndebug=true` to another build type) for
the tablet. Otherwise Mesa keeps its internal checks, which make compiling
shaders and drawing noticeably slower. To see whether an installed build has
them, run this with the path of the installed library. It prints a line if the
checks are in:

```sh
strings libgallium-*.so | grep -m1 "NIR validation failed"
```

## Repository notes

- Upstream Mesa license terms are in `licenses/` and the source file headers
  (`MIT` for Mesa code; bundled third-party components keep their own terms).
- Build outputs, local patches, backups and Python caches are ignored via
  `.gitignore`.
- The repository does not contain locally collected device dumps, firmware,
  calibration data, private keys or credentials, network profiles, personal
  logs or telemetry.

## AI-assisted project

This is an AI-assisted project: the code changes and documentation were
developed with help from AI tools, reviewed and tested by the repository
owner (`Vudek`). AI assistance does not replace human review or hardware
validation.
