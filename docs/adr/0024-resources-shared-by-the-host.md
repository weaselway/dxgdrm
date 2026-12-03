# 0024. The module takes resources the host shares with the VM

Status: Accepted

## Context

The viewer on Windows and weaselwayd in the VM want to share GPU textures, so
that a frame does not go through system memory. A texture can go two ways:

- **From the guest to Windows.** A Windows process can open a shared handle
  from the VM only after `D3DKMTRegisterVailProcess`, and only an elevated
  process may call that. weaselway used a `LocalSystem` service for it.
- **From Windows to the guest.** `D3DKMTDuplicateHandle` with the VM as the
  target process needs no elevation; a Medium integrity process may call it.
  The Windows dxgkrnl then sends `DXGK_VMBCOMMAND_DUPLICATEHANDLE_HOST`
  (command 5) on the VM's global VMBus channel, with the resource's private
  data, and waits up to 5 s for a `COMPLETETRANSACTION` reply. The 64-bit
  value in that reply is what the Windows caller gets back. The Linux dxgkrnl
  does not know command 5: it logs "unexpected host message" and never
  replies.

Neither interface is documented. The packet layout comes from disassembling
the Windows `dxgkrnl.sys` (build 26200, December 2026).

## Decision

- At load, the module finds `kallsyms_lookup_name` through a kprobe and looks
  up the dxgkrnl symbols it needs. It compiles against dxgkrnl's internal
  headers from the same kernel tree, so the struct layouts match (one build
  per kernel release, see 0006).
- It replaces the global channel's `onchannel_callback`. The replacement
  scans the inbound ring without moving its read index, copies every command
  5 to a work item, turns the packet in the ring into a
  `SENDWNFNOTIFICATION` that dxgkrnl ignores, and then calls dxgkrnl's
  callback.
- The work item builds a `dxgsharedresource` from the packet, as dxgkrnl's
  open-by-NT-handle path would, and wraps it in a `dxgresource` file with
  dxgkrnl's file operations. It replies with a random, non-zero 64-bit token.
- `DXGDRM_CLAIM_HOST_RESOURCE` trades a token for an fd of that file, once.
  Tokens expire 10 s after the share, and at most 32 can be pending.
- `DXGDRM_GET_FRAME` also returns the host adapter LUID of the primary
  plane's shared handle, so the presenter can tell the viewer which GPU to
  create its textures on.
- If a symbol is missing or the channel is not set up at load, host sharing
  stays off: the claim ioctl returns `-ENODEV`, and the rest works as before.
- The driver version is 1.3.

## Consequences

- To Mesa and to dxgkrnl's own ioctls, a claimed fd is a shared handle like
  any other: `OpenSharedHandle` and the EGL dma-buf import both work on it.
- No Windows service and no elevation are needed for zero-copy frames.
- The module depends on dxgkrnl internals that are not exported: symbol
  names, struct layouts and the callback. A kernel update that changes them
  needs a code change, not just a rebuild.
- A command 5 that arrives after the scan but before dxgkrnl empties the
  ring reaches dxgkrnl and is dropped. The Windows call fails after 5 s, and
  the viewer has to fall back.
- Any process that can open the render node can claim a token it knows. The
  tokens are random, so it would have to guess 64 bits within 10 s.
- A Windows update can change the packet layout. The module checks every
  size against the packet length, so a changed layout makes shares fail, not
  corrupt memory.
