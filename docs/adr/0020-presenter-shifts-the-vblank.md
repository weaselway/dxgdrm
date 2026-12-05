# 0020. The presenter shifts the vblank

Status: Accepted

## Context

The virtual vblank (0019) runs at the Windows monitor's rate, but in a random
phase to it, and it drifts as fast as the two clocks differ. A frame that
reaches the viewer just after the monitor's vblank waits almost a whole
refresh to be shown; one that reaches it just before misses it under any
jitter. Only the viewer can see where the frames land, and only this driver
can move the vblank.

## Decision

- `DXGDRM_SHIFT_VBLANK` moves an output's vblank by a signed number of
  nanoseconds, up to 1 s. A later call replaces what is not applied yet.
  Each output has its own phase, since each viewer window can be on its own
  monitor.
- The vblank timer's `handle_vblank_timeout` hook moves the next expiry by at
  most a 32nd of a frame per vblank (0.26 ms at 120 Hz). The vblank core
  counts vblanks from timestamps, and a tick that moves by less than half a
  frame is still one vblank. The cap was a quarter of a frame at first; at
  120 Hz a 1 ms shift earlier then shortened a single frame by 1 ms, and
  mutter often missed that vblank. The timestamp (expiry minus interval) moves with the expiry.
- Since driver version 1.4 the ioctl also takes a period (`period_ns`, the
  former padding): the client's monitor's real refresh period, as the viewer
  measures it. The hook then moves every vblank by the difference to the
  mode's period, so the vblank runs at the monitor's real rate and the phase
  holds. The mode's rate is the one Windows reports, which can be off by
  about 100 ppm (60.048 Hz reported, 60.055 Hz measured on the HD 630). A
  period more than 1% off the mode's is refused (`EINVAL`) and checked again
  in the hook, since the mode may change; 0 means the mode's period.
- The driver remembers the next expiry. When the vblank is turned on again
  after DRM's idle delay, the timer starts on that grid instead of one frame
  from now, so the phase survives idle periods.
- The driver knows nothing about the Windows monitor. The presenter decides
  how far to shift, from what the viewer measures.

## Consequences

- One vblank is up to a 32nd of a frame longer or shorter while a shift is
  applied, so a 1 ms shift takes 4 vblanks at 120 Hz. mutter sees that in the
  presentation times and follows.
- With a period, the presenter only has to correct the phase after load
  changes, not a steady drift.
- The phase after idle is only as good as the two clocks: it drifts while the
  vblank is off, until the presenter corrects it again.
- Like the other presenter ioctls it is allowed on the render node (0014), so
  any local process can move the vblank.
