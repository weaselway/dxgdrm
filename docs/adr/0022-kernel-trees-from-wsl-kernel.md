# 0022. Kernel trees come from wsl-kernel, with a pinned nixpkgs

Status: Accepted

## Context

The flake built the prepared kernel trees itself, with weaselway's nixpkgs
through `follows`. Each nixpkgs update that changed stdenv rebuilt both trees
in weaselway's CI, although the modules depend only on the kernel source, its
config and kgcc. weaselway's Bluetooth modules (weaselway 0035) need the same
trees and copied the kbuild setup from here.

## Decision

- The trees, kgcc, the configs and the kernel list (`kernels.json`,
  `update-kernels.py`) live in
  [wsl-kernel](https://github.com/weaselway/wsl-kernel). Its nixpkgs is pinned
  and nobody overrides it with `follows`; this flake's `nixpkgs` follows it.
- The trees are stock: Microsoft's source and captured config, nothing else.
- wsl-kernel's `mkModules` builds modules in a copy of a tree, without
  rebuilding `vmlinux`. dxgdrm uses it for one derivation per release, which
  applies `kernel-drm-as-modules.patch`, runs `build-drm-modules.sh` (0017)
  and then builds dxgdrm with `M=`.
- The dev shell's `KDIR` is a tree with the DRM modules built, made on demand.
- wsl-kernel also has arm64 trees, for WSL on Windows on ARM. The flake
  builds `dxgdrm-arm64-<release>` and `dxgdrm-all-arm64` from them with the
  same arguments.
- CI builds the flake's packages: the x86_64 ones on x86_64 runners, the
  arm64 ones on arm runners. The trees come from weaselway.cachix.org, where
  wsl-kernel's CI pushes them. A release packs each package as
  `dxgdrm-amd64-<release>.tar.gz` or `dxgdrm-arm64-<release>.tar.gz`
  (`dxgdrm-<release>.tar.gz` for x86_64 up to v1.6.2).

## Consequences

- A nixpkgs update elsewhere no longer rebuilds the trees. Using the pinned
  nixpkgs means evaluating weaselway downloads a second nixpkgs source.
- Adding a kernel touches three repos: wsl-kernel, then dxgdrm's lock, then
  weaselway's.
- dxgdrm and the Bluetooth modules no longer share a tree with the DRM patch
  applied. Each derivation copies a tree of about 130 MB to build in.
- The modules are no longer byte-identical to earlier builds, because the
  build directory changed: the DRM modules differ in their build ID only,
  dxgdrm.ko also in the header paths of its `WARN()` strings. Symbol CRCs
  and modinfo are the same (checked for both releases).
