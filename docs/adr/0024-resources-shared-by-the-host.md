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
- It calls the dxgkrnl functions, and `kallsyms_lookup_name` itself,
  through static calls (call sites that the kernel patches into direct
  jumps), not function pointers. The WSL kernel enables IBT (Indirect
  Branch Tracking, a CPU check that an indirect call lands on an `ENDBR`
  instruction). The kernel removes `ENDBR` from functions whose address
  nothing takes, and the kprobe gives `kallsyms_lookup_name`'s address
  behind it. Version 1.5.0 called them through pointers and crashed at load
  on CPUs with IBT.
- It puts return probes (kretprobes) on `hv_pkt_iter_first` and
  `__hv_pkt_iter_next`, the VMBus functions that hand dxgkrnl each packet
  of the global channel as a private copy. The probes ignore other
  channels. For a command 5, the probe copies the packet to a work item and
  turns dxgkrnl's copy into a `SENDWNFNOTIFICATION`, which dxgkrnl ignores.
  The probe sees every packet dxgkrnl reads, also one that arrives while
  dxgkrnl is emptying the ring. An earlier version scanned the ring before
  calling dxgkrnl's callback and missed those; their shares failed after
  5 s (2 of 17 shares in a window resize test).
- The work item builds a `dxgsharedresource` from the packet, as dxgkrnl's
  open-by-NT-handle path would, and wraps it in a `dxgresource` file with
  dxgkrnl's file operations. It replies with a random, non-zero 64-bit token.
- `DXGDRM_CLAIM_HOST_RESOURCE` trades a token for an fd of that file, once.
  Tokens expire 10 s after the share, and at most 32 can be pending; a
  33rd share drops the oldest pending one instead of failing. A
  delayed work item frees the expired ones, so an unclaimed texture does
  not stay in memory until the next share.
- `DXGDRM_GET_FRAME` also returns the host adapter LUID of the primary
  plane's shared handle, so the presenter can tell the viewer which GPU to
  create its textures on.
- If a symbol is missing, the channel is not set up at load, or the probes
  cannot be registered, host sharing stays off: the claim ioctl returns `-ENODEV`, and the rest works as before.
- The driver version is 1.3.

## Consequences

- To Mesa and to dxgkrnl's own ioctls, a claimed fd is a shared handle like
  any other: `OpenSharedHandle` and the EGL dma-buf import both work on it.
- No Windows service and no elevation are needed for zero-copy frames.
- The module depends on dxgkrnl internals that are not exported: symbol
  names, struct layouts, and the VMBus iterator dxgkrnl reads packets
  with. A kernel update that changes them
  needs a code change, not just a rebuild.
- The probes run for every VMBus channel that uses the iterator, such as
  networking. For those, the entry handler only compares a pointer and
  installs no return hook.
- Any process that can open the render node can claim a token it knows. The
  tokens are random, so it would have to guess 64 bits within 10 s.
- A Windows update can change the packet layout. The module checks every
  size against the packet length, so a changed layout makes shares fail, not
  corrupt memory.
