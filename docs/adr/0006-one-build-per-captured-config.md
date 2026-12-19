# 0006. One build per captured kernel config, keyed on the release

Status: Accepted. The configs and the kernel list moved to wsl-kernel
(0022).

## Context

Everyone on a given WSL release runs the same Microsoft-built kernel, so a
module built for that release loads on every such machine. A WSL update moves
the release string, and the old module is rejected. CI runners are not WSL, so
`uname -r` cannot tell the build which kernel to target.

## Decision

- `conf/kernel-<release>.conf` holds the config of each supported kernel,
  named after its release. The release comes from the file name, because the
  config does not state it, and is checked against the prepared tree's
  `kernel.release`.
- CI builds the flake's package of each release, one matrix leg each (see
  0022).
- wsl-kernel's `kernels.json` lists the source hash of each release.
  `dxgdrm-all` contains one module per release, at
  `lib/modules/<release>/extra/dxgdrm.ko`, plus the udev rules. For kernels
  without DRM core it also carries those modules and a `modules.dep` (see
  0017).

## Consequences

- Supported are the kernels of every full WSL release from 3.0.1 on, plus
  the kernel of the newest WSL release if that is a pre-release. wsl-kernel's
  `update-kernels.py` applies this rule each day: it adds a kernel with the
  configs from the kernel images in the release's MSIs, and removes kernels
  no release covers any more. Nothing else names a kernel version.
- The loader picks the module matching `uname -r`, and a kernel without a
  build is a missing file, not a vermagic error.
- The supported kernels are listed in
  [wsl-kernel's README](https://github.com/weaselway/wsl-kernel#kernel-releases),
  on x86_64 and arm64. `6.18.33.2` was dropped: it has
  no DRM vblank timer helpers (`drm_vblank_helper.h`), which 0019 needs. A custom kernel set with
  `kernel=` in `.wslconfig` is not covered.
