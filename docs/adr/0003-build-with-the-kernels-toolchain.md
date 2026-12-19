# 0003. Build with the WSL kernel's own toolchain

Status: Accepted

## Context

WSL ships no `/lib/modules/$(uname -r)/build` and no headers package. The WSL
kernel sets `CONFIG_MODVERSIONS`, and the symbol CRCs depend on the compiler.
A module built with Fedora's gcc, and later with nixpkgs' gcc, was rejected
("disagrees about version of symbol module_layout"). `--force-modversion`
loads it, but taints the kernel.

`/proc/version` and `CONFIG_CC_VERSION_TEXT` report `gcc (GCC) 13.2.0`. The
bare `(GCC)` means a vanilla upstream build. No distribution's compiler looks
like that.

## Decision

- The module and the kernel tree it is built against are compiled with the
  kernel.org crosstool gcc 13.2.0 and its binutils 2.41 (`3ebd9f7`,
  `f9642ec`), called kgcc. The download is pinned by SHA256.
- The kernel trees come from wsl-kernel (0022). Each is the
  `microsoft/WSL2-Linux-Kernel` tag of a release, with `vmlinux` and
  `modules_prepare` built by kgcc and `kernel.release` checked.
- kernel.org builds kgcc for x86_64 and arm64 hosts, for both targets.
  wsl-kernel picks the one for the build machine, so both kernels build on
  either host.
- One place decides the compiler for both sides: wsl-kernel's build
  environment sets `KGCC`, which the flake's dev shell exports and the
  Makefile passes as `CC`.
- The configure phase runs `olddefconfig` and fails if the `.config` differs
  from the captured one, apart from a few lines that cannot change a CRC. A
  toolchain mismatch shows up before the long `vmlinux` build.
- The flake runs kgcc's binaries through `ld.so` wrappers rather than
  patchelf, which qemu-user cannot map on a 16K-page host.

## Consequences

- The module loads without forcing, and can be built once and shipped to
  every machine on the same kernel release.
- An x86_64 tree built on an arm64 host has the same `vmlinux.symvers` as one
  built on x86_64. The CRCs of the arm64 `6.18.58.1` tree match all 5962
  `vmlinux` symbols that WSL 3.0.5's own arm64 modules import.
- Preparing the kernel tree takes about 6 minutes. The tree wsl-kernel keeps
  is about 130 MB.
