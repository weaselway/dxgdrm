# 0010. The kernel tree stays out of the module's runtime closure

Status: Accepted

## Context

The module's debug info, and a `__FILE__` string from an inline kernel header,
contain store paths of the prepared kernel tree. Nix therefore counted the
tree, and kgcc and gcc through it, as runtime dependencies of the module:
2 GB of weaselway's NixOS-WSL image, which GitHub limits to 2 GiB per release
asset.

## Decision

- The flake strips the module's debug info. The symbol versions stay.
- The flake also removes `.BTF` and `.BTF.base` (the type information the
  kernel checks at load time). They describe the rebuilt vmlinux, whose type
  IDs differ from WSL's, and the arm64 kernels refuse such a module with
  `BTF: -22`. The x86_64 kernels only warn
  (`CONFIG_MODULE_ALLOW_BTF_MISMATCH=y`). Without BTF, BPF tools cannot
  trace the module's types.
- The remaining store hash is blanked.
- The package forbids references to the kernel tree and the toolchain, so the
  build fails if one comes back.

## Consequences

- The module adds almost nothing to the image.
- Debugging a crash in the module needs a local build with debug info.
- The `result` link of a local `nix build` is the GC root that keeps the
  kernel tree. Deleting it frees the space, and the next build redoes the
  tree.
