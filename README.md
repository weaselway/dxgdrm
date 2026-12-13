# dxgdrm

A DRM device for the d3d12 Mesa driver under WSL: a render node, and a virtual
display for a compositor to drive.

WSL exposes the GPU as `/dev/dxg`, a dxgkrnl channel, and never creates a DRM
node. Mesa does not need one: the d3d12 gallium driver talks to dxcore
directly. Much of userspace does, and this module does three things about
it:

- **A render node to be identified by.** Chromium's Ozone/Wayland backend
  looks for a render node and treats one that cannot answer
  `DRM_IOCTL_VERSION` as fatal. Buffers still come from d3d12; the node is a
  path to open, identify and hand to `gbm_create_device()`.
- **Real fences.** D3D12 reports completion through an eventfd, while every
  consumer on the Linux side wants a sync_file. `DXGDRM_FENCE_FROM_EVENTFD`
  turns one into the other, and the node carries `drm_syncobj`s.
- **A virtual display.** Four outputs, each a CRTC with a primary plane
  (with `FB_DAMAGE_CLIPS`) and a cursor plane (with a hotspot), and a
  connector. Output 0 is connected from the start, the presenter connects
  the others. An unmodified compositor, mutter's or KWin's native backend, scans out to
  it like to any other KMS device. There is no hardware behind the planes:
  each commit is handed to a userspace presenter, which reads the frame back
  and gets it to Windows. That presenter is `weaselwayd` in
  [weaselway/weaselway].

## The virtual display

The compositor uses the primary node, `card0`. The presenter's side is a
handful of ioctls on the render node, described in
[dxgdrm_drm.h](dxgdrm_drm.h). Each takes the output it is about:

| ioctl | What it does |
|---|---|
| `DXGDRM_GET_FRAME` | Waits for a commit and says what is on the planes: the buffer, its size and format, the damage since the last call, the cursor's image, position and hotspot, since 1.5 the frame's colour space and transfer curve, and whether a compositor owns the display. The node polls readable when there is something to fetch, and `DXGDRM_GET_FRAME_NOWAIT` does not block. |
| `DXGDRM_ACK_FRAME` | Says the presenter has taken a frame. The compositor's page flip completes only then, which holds it to the pace frames can be read back at. |
| `DXGDRM_READ_PIXELS` | Copies a dumb buffer's pixels out. |
| `DXGDRM_SET_MODE` | Connects or disconnects an output and sets the one mode its connector offers, its suggested position and physical size, and since 1.5 its EDID, which says whether the output can do HDR ([0027](docs/adr/0027-edid-and-hdr-properties.md)); a hotplug event tells the compositor. |
| `DXGDRM_SHIFT_VBLANK` | Moves the virtual vblank in time, to line the frames up with the client's monitor, and since 1.4 sets the client monitor's measured refresh period. |
| `DXGDRM_FENCE_FROM_EVENTFD` | The fence conversion above. |
| `DXGDRM_DMABUF_TO_SHARED` | Gives the shared handle inside a dma-buf exported from a wrapped one, for an importer's `OpenSharedHandle`. |
| `DXGDRM_CLAIM_HOST_RESOURCE` | Trades the token a Windows process got from `D3DKMTDuplicateHandle` for a shared handle fd ([0024](docs/adr/0024-resources-shared-by-the-host.md)). |

A framebuffer is one of two things:

- **A d3d12 buffer.** It leaves Mesa as a D3D12 shared handle, an fd that is
  not a dma-buf. `PRIME_FD_TO_HANDLE` on this node accepts those and wraps the
  file, so the buffer has a GEM handle to make a framebuffer from. The
  presenter gets an fd for the same shared handle and opens it on its own
  device. `PRIME_HANDLE_TO_FD` turns the wrapped file into a real dma-buf,
  whose reservation object carries implicit fences
  ([ADR 0021](docs/adr/0021-shared-handles-leave-as-dma-bufs.md)).
- **A dumb buffer**, for the cursor plane and for anything that draws without
  the GPU.

Mesa has to know the node: the weaselway mesa has a `dxgdrm` entry in its pipe
loader that creates the d3d12 screen. An unpatched Mesa gets software rendering
here.

Module parameters: `width`, `height` and `refresh` (output 0's mode until a
presenter sets one, 1920x1080 at 60 Hz; `refresh` is also the default rate of
the others), `flip_timeout_ms` (complete a page flip after this long if the
presenter has not acknowledged it, 100), and `fence_timeout_ms` (10 s).

The header comment in [dxgdrm_drv.c](dxgdrm_drv.c) has the full rationale, including
why the driver is named `dxgdrm` rather than something Mesa or Chromium would
try to treat specially.

[99-dxgdrm.rules](99-dxgdrm.rules) opens up permissions on both nodes as soon
as the module loads.

## Releases

Each `v*` tag gets a GitHub release, built by CI, with one
`dxgdrm-<arch>-<kernel release>.tar.gz` per supported WSL kernel and
architecture: `amd64` for x86_64, `arm64` for WSL on Windows on ARM. Releases
up to v1.6.2 name the x86_64 tarballs `dxgdrm-<kernel release>.tar.gz`.

Each tarball contains `lib/modules/<kernel release>/extra/` with `dxgdrm.ko`,
the DRM core modules that kernel lacks and a `modules.dep`, plus the udev
rules under `lib/udev/rules.d/`. Unpack it into a directory and load the module from
there; `modprobe` loads the DRM core modules first:

```sh
arch=$(uname -m | sed 's/x86_64/amd64/; s/aarch64/arm64/')
sudo mkdir -p /opt/dxgdrm
curl -fL https://github.com/weaselway/dxgdrm/releases/latest/download/dxgdrm-$arch-$(uname -r).tar.gz |
    sudo tar -C /opt/dxgdrm -xz
sudo modprobe -d /opt/dxgdrm dxgdrm
```

The arm64 modules are built but not yet tested on an ARM device.

## Building and loading

WSL has no `/lib/modules/$(uname -r)/build`, so the build uses prepared kernel
trees from [wsl-kernel](https://github.com/weaselway/wsl-kernel), one per
supported WSL kernel release. Building needs Nix with flakes:

```sh
nix build                  # on Windows on ARM: nix build .#dxgdrm-all-arm64
sudo modprobe -d result dxgdrm
sudo udevadm trigger --subsystem-match=drm
sudo udevadm settle
```

`result` has the same layout as a release tarball, with one module per
supported kernel release. Nix downloads the kernel trees from
weaselway.cachix.org if you add it as a substituter. Otherwise it builds one
tree per release, which takes about 6 minutes and 1.8 GB each.

To change the module, build it with `make` in the dev shell. It sets `KDIR` to
the tree of the newest x86_64 kernel release, with the DRM modules that release
lacks already built, and `KGCC` to the compiler the kernel was built with.
Kernels from `6.18.54.1` on lack only the KMS helpers, so load those first:

```sh
nix develop
make
sudo modprobe $KDIR/drivers/gpu/drm/drm_kms_helper.ko
sudo modprobe ./dxgdrm.ko
```

Install the udev rules once. `/etc/udev/rules.d` is on the distro's own disk,
so they survive a reboot:

```sh
sudo install -D -m 0644 99-dxgdrm.rules /etc/udev/rules.d/99-dxgdrm.rules
sudo udevadm control --reload
```

There is no install step. WSL mounts `/usr/lib/modules/$(uname -r)` itself, as
an overlay whose upper layer lives in WSL's own mount namespace, so a module
copied into `.../extra` is gone again at the next `wsl --shutdown`, and
`modprobe dxgdrm` by name, which searches exactly there, then finds nothing.
The module is loaded from `result` or from this directory instead. The `./`
matters: `modprobe` only treats its argument as a file if it contains a slash.

Deploying this properly is [weaselway/weaselway]'s job: its NixOS image takes
the module from this repo's flake (see [WEASELWAY.md](WEASELWAY.md)) and loads
it once per boot from a systemd unit. This repo builds it and gets it loaded
for a look.

[weaselway/weaselway]: https://github.com/weaselway/weaselway

## Verifying

```sh
basename "$(readlink -f /sys/class/drm/renderD128/device/driver)"  # dxgdrm render
```

The render node hangs off a platform device the module registers, so its
driver symlink is what identifies it. To check the same thing the way the udev
rules match on it:

```sh
udevadm info -a /dev/dri/renderD128 | grep DRIVERS   # DRIVERS=="dxgdrm"
```

The display, with `drm_info` or `modetest` from libdrm:

```sh
modetest -M dxgdrm        # four connectors and CRTCs, each with a primary and a cursor plane
```

## Further reading

[BUILD-NOTES.md](BUILD-NOTES.md) explains why this needs its own kernel
build, why the compiler has to match the one the kernel was built with, and
whether the module can be prebuilt and copied to other machines.

## License

dxgdrm is licensed under the GNU General Public License, version 2 (see
[LICENSE](LICENSE)). The interface header `dxgdrm_drm.h` is GPL-2.0 with the
Linux syscall note, so user-space programs such as weaselwayd can include it
without becoming GPL themselves.
