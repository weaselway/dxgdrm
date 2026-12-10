# 0026. All builds go through the flake, and there is no install step

Status: Accepted

## Context

A module build needs a prepared tree of the exact WSL kernel release, built
with kgcc (0003). wsl-kernel provides those trees for x86_64 and arm64 (0022).
CI builds the flake's packages for every release on both architectures.

Loading a module has to happen in the WSL distro, on the running kernel, and
nothing written to `/lib/modules` survives a WSL restart (0005).

## Decision

- A full build is `nix build`. Its result is a module root (0005), loaded
  with `modprobe -d result dxgdrm`.
- For editing the module, the dev shell (`nix develop`) sets `KDIR` to the
  newest x86_64 tree with the DRM modules built, and `KGCC` to kgcc. The
  Makefile has no defaults for them and stops if `KDIR` is unset.
- The Makefile builds and cleans, nothing else. The install target was
  removed because of 0005 (`724a6c2`). Loading is a `modprobe` typed by hand.
- There is no container build. The Docker build it replaced fetched an
  x86_64-only kgcc and could not build for arm64.

## Consequences

- Building needs Nix with flakes. The kernel trees come from
  weaselway.cachix.org, or are built locally, about 6 minutes and 1.8 GB each
  (0003).
- The dev shell targets the newest x86_64 kernel only. Other releases and
  arm64 are built with `nix build`.
- Deploying the module is weaselway's job (see 0006 and weaselway 0022). This
  repository builds it and gets it loaded for a look.
