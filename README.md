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
| `DXGDRM_GET_FRAME` | Waits for a commit and says what is on the planes: the buffer, its size and format, the damage since the last call, the cursor's image, position and hotspot, and whether a compositor owns the display. The node polls readable when there is something to fetch, and `DXGDRM_GET_FRAME_NOWAIT` does not block. |
| `DXGDRM_ACK_FRAME` | Says the presenter has taken a frame. The compositor's page flip completes only then, which holds it to the pace frames can be read back at. |
| `DXGDRM_READ_PIXELS` | Copies a dumb buffer's pixels out. |
| `DXGDRM_SET_MODE` | Connects or disconnects an output and sets the one mode its connector offers, its suggested position and physical size; a hotplug event tells the compositor. |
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

Each `v*` tag gets a GitHub release with one `dxgdrm-<kernel release>.tar.gz`
per supported WSL kernel, built by CI, and one `dxgdrm-arm64-<kernel
release>.tar.gz` for the arm64 kernel of WSL on Windows on ARM. Each contains
`lib/modules/<kernel release>/extra/` with `dxgdrm.ko`, the DRM core modules
that kernel lacks and a `modules.dep`, plus the udev rules under
`lib/udev/rules.d/`. Unpack it into a directory and load the module from
there; `modprobe` loads the DRM core modules first:

```sh
sudo mkdir -p /opt/dxgdrm
curl -fL https://github.com/weaselway/dxgdrm/releases/latest/download/dxgdrm-$(uname -r).tar.gz |
    sudo tar -C /opt/dxgdrm -xz
sudo modprobe -d /opt/dxgdrm dxgdrm
```

On Windows on ARM, download `dxgdrm-arm64-$(uname -r).tar.gz` instead.
The arm64 modules are built but not yet tested on an ARM device.

## Building and loading

WSL has no `/lib/modules/$(uname -r)/build`, so building this module means
fetching the matching kernel source first. `docker-env.sh` does the whole
thing in a container and needs no build tooling on the host:

```sh
./docker-env.sh                 # build the kernel tree, then dxgdrm.ko
sudo modprobe ./dxgdrm.ko
sudo udevadm trigger --subsystem-match=drm
sudo udevadm settle
```

`6.18.40.1` is built without DRM core, `6.18.54.1` with DRM core but without
the KMS helpers. The build then produces what is missing as modules (all three
for 40.1, only `drm_kms_helper.ko` for 54.1), which have to be loaded before
`dxgdrm.ko`, in this order:

```sh
sudo modprobe ./build/wsl-kernel/drivers/video/hdmi.ko
sudo modprobe ./build/wsl-kernel/drivers/gpu/drm/drm.ko
sudo modprobe ./build/wsl-kernel/drivers/gpu/drm/drm_kms_helper.ko
```

Install the udev rules once. `/etc/udev/rules.d` is on the distro's own disk,
so they survive a reboot:

```sh
sudo install -D -m 0644 99-dxgdrm.rules /etc/udev/rules.d/99-dxgdrm.rules
sudo udevadm control --reload
```

The first run clones and builds the WSL kernel, which is slow. The result is
cached in `./build` and reused until a WSL kernel update moves `uname -r`.

There is no install step. WSL mounts `/usr/lib/modules/$(uname -r)` itself, as
an overlay whose upper layer lives in WSL's own mount namespace, so a module
copied into `.../extra` is gone again at the next `wsl --shutdown`, and
`modprobe dxgdrm` by name, which searches exactly there, then finds nothing.
The module is loaded straight out of this directory instead. The `./` matters:
`modprobe` only treats its argument as a file if it contains a slash.

The last commands run on the host: they load the module into the kernel the
container shares, which isn't something to do from inside it. Everything else
should go through `docker-env.sh`.

Requires Docker, and `sudo` on the host for the `modprobe`/`udevadm` steps.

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
build, why the compiler has to match the one the kernel was built with, what
the container setup does, and whether the module can be prebuilt and copied
to other machines.

## License

dxgdrm is licensed under the GNU General Public License, version 2 (see
[LICENSE](LICENSE)). The interface header `dxgdrm_drm.h` is GPL-2.0 with the
Linux syscall note, so user-space programs such as weaselwayd can include it
without becoming GPL themselves.
