# 0027. The presenter gives each output an EDID, and the connectors carry the HDR properties

Status: Accepted

## Context

Windows can show HDR (high dynamic range: brighter highlights and a wider
colour range, sent to the monitor as HDR10) and 10 bits per colour channel.
weaselway passes both on from the guest's compositor to the viewer
(weaselway 0042). A Linux compositor decides whether an output can do HDR
from three things on its connector:

- the EDID (the data block a monitor uses to describe itself), which states
  the colours, the luminance and whether the monitor takes HDR10;
- the `Colorspace` property, where the compositor asks for BT.2020 (the wide
  colour space HDR10 uses);
- the `HDR_OUTPUT_METADATA` property, where it asks for the PQ transfer curve
  (the brightness encoding of HDR10).

Up to driver 1.4, dxgdrm's connectors had no EDID and neither property, and
the primary planes offered only 8-bit formats. Only the presenter knows
whether Windows has HDR on for the monitor that shows an output, and which
colours and luminance that monitor has, so the EDID has to come from it.

## Decision

- The primary planes also offer `XBGR2101010` and `ABGR2101010`. Direct3D's
  10-bit format, `R10G10B10A2`, is DRM's `ABGR2101010`, and Mesa's d3d12
  driver cannot allocate `XRGB2101010`. mutter and Hyprland fall back to
  `XBGR2101010` when `XRGB2101010` is missing.
- Each connector has a `Colorspace` property with the values "Default" and
  "BT2020_RGB", an `HDR_OUTPUT_METADATA` property and an `EDID` property.
  The DRM core attaches the EDID property by itself only to connector types
  other than virtual, so dxgdrm attaches it.
- `DXGDRM_SET_MODE` takes an EDID: a user pointer and a size of 0 or 128 to
  512 bytes in steps of 128. The module rejects other sizes, a non-zero pad
  field and bytes that `drm_edid_valid` refuses with `-EINVAL`. Different
  bytes count as a change and send a hotplug event; the same bytes again do
  not. `get_modes` hands the EDID to `drm_edid_connector_update`, then sets
  the physical size from `SET_MODE`, because that call resets it. The EDID
  adds no modes: the one mode still comes from `SET_MODE`.
- `DXGDRM_GET_FRAME` reports the frame's tag: `colorspace` (0 default, 9
  BT2020_RGB) and `eotf` (0 SDR, 2 PQ, from `HDR_OUTPUT_METADATA`; 0 without
  a metadata blob). `atomic_flush` compares the tag of the connector on its
  CRTC with the stored one. A changed tag marks the frame fully damaged. A
  commit that changes only the tag counts as a new frame, because the
  primary plane's update ignores a commit that keeps the same framebuffer.
  The flip then waits for the presenter's acknowledgement like any frame
  (0019).
- No HDR metadata beyond the transfer curve reaches the presenter: no
  mastering values, MaxCLL or MaxFALL. Microsoft's documentation says
  Windows does not promise to pass `SetHDRMetaData` on to the monitor.
- Both structs grow at their end, so an older presenter's shorter struct is
  zero-extended (0009) and means "no EDID". This is driver version 1.5.

## Consequences

- KWin, mutter and Hyprland (with weaselway's aquamarine patch) offer HDR
  when the EDID offers it, and set the two properties. weaselwayd tags each
  frame it passes to the viewer with them.
- The EDID changes when Windows turns HDR on or off, and with a laptop's
  brightness. Each change is a hotplug event, after which the compositor
  sets up the output again.
- dxgdrm sets `hotplug_mode_update` on its connectors, so the size follows
  the viewer's window. mutter therefore ignores its saved monitor
  configuration after startup and keeps the current one on a hotplug. After
  Windows turns HDR off and on again, GNOME stays in SDR until the user
  turns HDR on again in Settings.
- There is no `max bpc` property: KWin's and mutter's HDR checks do not read
  it. There is no `GAMMA_LUT` or `CTM` either, the properties compositors
  use for Night Light on real hardware.
- A commit that changes only `HDR_OUTPUT_METADATA`, without
  `DRM_MODE_ATOMIC_ALLOW_MODESET`, reaches `atomic_flush` and shows up in the
  next `GET_FRAME` as a new frame with full damage and `eotf` 2. This was
  tested on x1win with a small test program.
