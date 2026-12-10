# Build notes

Background for [README.md](README.md). None of this is needed to build or
install the module. It explains why the build is shaped the way it is.

## Why this needs its own kernel build

WSL ships no `/lib/modules/$(uname -r)/build`, and the running kernel is
Microsoft's, not the distro's, so there is no `linux-headers` package to
install. Building this module out of tree means fetching the matching kernel
source and preparing it far enough to produce `Module.symvers`, since
`CONFIG_MODVERSIONS=y` makes the symbol CRCs matter.

[wsl-kernel](https://github.com/weaselway/wsl-kernel) provides that tree for
each supported release, as `wsl-kernel-dev-<release>` and, for arm64,
`wsl-kernel-dev-arm64-<release>`. It fetches the `microsoft/WSL2-Linux-Kernel`
tag of the release, configures it with the config the shipped kernel was built
with, and builds `vmlinux` and `modules_prepare`, the minimum an out-of-tree
module needs.

The configs are named after the kernel release, because the build cannot ask
`uname -r`: on anything but that WSL kernel, CI runners included, it names the
wrong kernel. The release has to come from the file name because the config
does not state it. The version in it is the tree's, and the
`-microsoft-standard-WSL2` suffix is `CONFIG_LOCALVERSION`, but nothing pairs
them. The build checks this: the prepared tree's
`include/config/kernel.release` has to match.

## Matching the kernel's compiler

MODVERSIONS CRCs depend on the compiler, so a module built with the wrong one
is rejected with `disagrees about version of symbol module_layout`.
`modprobe --force-modversion` loads it anyway, and the struct layouts do match
(`CONFIG_RANDSTRUCT_NONE`, and the config differs only in compiler-capability
autodetects). But forcing taints the kernel, so it is no way to deploy.

`/proc/version` and `CONFIG_CC_VERSION_TEXT` both report that the running
kernel was built with `gcc (GCC) 13.2.0`. The bare `(GCC)` means a vanilla
upstream build with `--with-pkgversion` left at its default. No distro
compiler looks like that: Fedora 39 shipped 13.2.1 stamped
`(Red Hat 13.2.1-6)`, Ubuntu stamps `(Ubuntu 13.2.0-23ubuntu4)`, and no Fedora
ever shipped 13.2.0 at all. The kernel.org crosstool builds do, so that is
where the toolchain comes from. wsl-kernel calls it kgcc and fetches the build
for the host it runs on, x86_64 or arm64.

`vmlinux` and the module are both built with kgcc. They have to agree, because
the module is checked against the CRCs in the `Module.symvers` that the
`vmlinux` build produced. So one place decides the compiler: wsl-kernel's
build environment sets `KGCC`, the flake's packages build with it, and the dev
shell exports it for the [Makefile](Makefile), which passes it as `CC`.

Only the target compiler and binutils come from kgcc. Host programs
(`genksyms` and the rest of `scripts/`) are built with nixpkgs' gcc. kgcc is a
`nolibc` toolchain and cannot build them, and they do not feed the CRCs, which
come from the target compiler's preprocessor output.

This reproduces the CRCs exactly, confirmed by loading the module without
`--force-modversion`. An x86_64 tree built on an arm64 host has the same
`vmlinux.symvers` as one built on x86_64. The CRCs of the arm64 `6.18.58.1`
tree match all 5962 `vmlinux` symbols that WSL 3.0.5's own arm64 modules
import.

## Kernels without DRM core

Up to `6.18.35.2` the WSL kernel had `CONFIG_DRM=y`. From `6.18.40.1` on it is
unset, and nothing in WSL's own module image provides it either, so `dxgdrm`
has nothing to link against. The build makes up for that by building DRM core
from the same kernel tree as modules (`hdmi.ko`, `drm.ko` and
`drm_kms_helper.ko`), which are loaded ahead of `dxgdrm.ko`. The flake runs
[build-drm-modules.sh](build-drm-modules.sh) for that whenever the kernel's
config has `CONFIG_DRM` unset.

`6.18.54.1` brought `CONFIG_DRM=y` back (for vgem), but without
`CONFIG_DRM_KMS_HELPER`. There only `drm_kms_helper.ko` is built, and the
config may change in nothing but `DRM_KMS_HELPER=m`: DRM core is in `vmlinux`,
so any other DRM option would compile code for a kernel WSL does not ship.
A symbol the module needs that the stock `vmlinux` does not export fails
modpost.

The constraint is that `vmlinux` must stay what WSL ships: the modules are
loaded into Microsoft's kernel, not into one built here. Enabling DRM in the
config would normally break that in one place, because `DRM` selects `HDMI`,
which is a bool and puts `hdmi.o` into `vmlinux`.
[kernel-drm-as-modules.patch](kernel-drm-as-modules.patch) makes it a tristate,
so that it follows `DRM=m` into a module of its own, and gives
`DRM_KMS_HELPER` a prompt, since only an in-tree driver could select it
otherwise. With that, enabling `DRM=m` changes no option outside DRM apart from
`HDMI=m`, and the script fails if it ever does.

`vmlinux` is built first, from the stock config, and is not rebuilt afterwards:
the three modules are built as single targets, which also avoids building the
several hundred modules the stock config enables. `DRM_FBDEV_EMULATION` is
turned off because it would select a built-in console option.

That the stock kernel's exports are unaffected was checked once for `6.18.40.1`
by building `vmlinux` both ways: all 11526 exported symbols kept their CRC, and
the only additions were the `hdmi_*` functions, three of which `drm.ko`
imports.

## Can the module be prebuilt and shipped?

Yes. Everyone on a given WSL release runs the identical Microsoft-built kernel,
so vermagic (`UTS_RELEASE` plus a few config flags) and the struct layouts are
the same everywhere, and a build with kgcc gets the same CRCs. Put `dxgdrm.ko`
somewhere on the distro's own disk, `modprobe` it by that path once per boot,
and ship `99-dxgdrm.rules` alongside it. The release tarballs do this, one per
kernel release and architecture.

Not `/lib/modules/$(uname -r)/extra` and `depmod -a`, which is the obvious
answer and the wrong one, see below.

Caveats:

- `uname -r` has to match exactly. A WSL kernel update moves the release string
  and the module is rejected, so a prebuilt module needs a rebuild per
  servicing release. The packages store each module under
  `lib/modules/<release>/`, so a stale one is a missing file rather than a
  vermagic error.
- x86_64 and arm64 need separate builds.
- A custom kernel via `kernel=` in `.wslconfig` is a different config and
  release, so it voids this.

## Why not /lib/modules

WSL mounts `/usr/lib/modules/$(uname -r)` itself, at boot, as an overlay:

```
none on /usr/lib/modules/6.18.33.2-microsoft-standard-WSL2 type overlay
  (lowerdir=/modules,
   upperdir=/lib/modules/6.18.33.2-microsoft-standard-WSL2/rw/upper,
   workdir=/lib/modules/6.18.33.2-microsoft-standard-WSL2/rw/work)
```

`lowerdir=/modules` is WSL's own module image, and neither it nor the `rw`
directory the upper and work layers name is reachable from inside the distro:
they exist in WSL's init mount namespace. A write into `.../extra` therefore
lands in a layer that is discarded at the next `wsl --shutdown`, taking the
`depmod` index that pointed at it along too. It looks like it worked, right up
until the reboot.

So `modprobe dxgdrm` by name cannot be the deployment story: the one directory
it searches is the one that does not keep anything. `modprobe` given a path
containing a slash loads that file directly instead, which is what both the
`modprobe ./dxgdrm.ko` in [README.md](README.md) and the weaselway repo's
`prep-session.sh` used to do. It skips
`modules.dep`, which costs nothing while `dxgdrm` links only against a built-in
DRM core.

On kernels where DRM core is a set of modules too, the order matters, and the
flake's package carries its own `modules.dep` for that: it is laid out as
`lib/modules/<release>/`, and `modprobe -d <package> dxgdrm` uses it as the
module root in place of `/`.
