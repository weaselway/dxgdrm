# 0021. Wrapped shared handles can leave as dma-bufs

Status: Accepted

## Context

A D3D12 shared handle carries no fences (see 0012). A producer that hands one
to a compositor has to wait for its own GPU work first, or pass a fence over
the protocol (linux-drm-syncobj-v1). Vulkan WSI, and compositors such as
mutter, know a third way: implicit sync through the dma-buf's reservation
object (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE` on the producer side, `poll()` or
`DMA_BUF_IOCTL_EXPORT_SYNC_FILE` on the compositor side). Those ioctls fail on
a shared handle, because it is not a dma-buf.

## Decision

- A shared handle imported with `PRIME_FD_TO_HANDLE` can be exported again
  with `PRIME_HANDLE_TO_FD`. That is core PRIME, unchanged: the result is a
  real dma-buf, and its reservation object is the GEM object's.
- `DXGDRM_DMABUF_TO_SHARED` gives an importer the shared handle inside such a
  dma-buf, because a D3D12 device can only open the shared handle. It takes and
  returns fds, not GEM handles, so it cannot close a handle a compositor holds
  for the same object. Any other dma-buf gets `-EINVAL`.
- The GEM objects say they have no pages (`get_sg_table` fails), so another
  device's attach fails instead of hitting a WARN in DRM core.
- The driver version is 1.1, which is how Mesa finds out the ioctl is there.

## Consequences

- dzn exports its WSI images this way. WSI's implicit sync then works, and
  mutter waits for the fences before it uses the buffer.
- The d3d12 Gallium driver exports every buffer this way, which covers GL,
  GBM and VA-API. It puts the fence of each batch that writes such a buffer
  into the dma-buf with `DMA_BUF_IOCTL_IMPORT_SYNC_FILE`, instead of
  waiting for the GPU on the CPU (Mesa wsl-adr 0004). A GL client on a
  compositor without linux-drm-syncobj-v1, such as Chromium on niri, can
  push its own fence the same way. On a plain shared handle that ioctl
  fails, the fence is lost, and the compositor sometimes samples a frame
  that the GPU has not finished.
- Every importer of these dma-bufs has to call the ioctl first: the weaselway
  Mesa does that in `d3d12_resource_from_handle`. A Mesa without it cannot
  import them, so the module and Mesa have to be updated together.
- Only consumers that look at the reservation object wait for the fences.
  The weaselway d3d12 driver polls the dma-buf of every imported buffer
  before it submits work that uses it, so a d3d12 GL compositor that leaves
  the wait to the driver (sway, Xwayland) is covered too.
- A framebuffer made from such a dma-buf resolves to the same GEM object, so
  the presenter still finds the shared handle.
- Other DRM drivers still cannot import these buffers.
