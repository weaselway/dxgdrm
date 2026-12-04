# 0025. Nonblocking commits that are ready run in the caller's thread

Status: Accepted

## Context

`drm_atomic_helper_commit()` runs the tail of a nonblocking commit in a
kworker on `system_unbound_wq`. The tail calls the CRTC's `atomic_flush`,
which arms the flip event (0019). The kworker is an ordinary `SCHED_OTHER`
thread. On a busy VM it can wait several milliseconds for a CPU.

KWin commits about 1.4 ms before the vblank, from a `SCHED_RR` thread. In a
fullscreen load test at 2560x1440 with Plasma, while Baloo indexed files, the
kworker's `atomic_flush` came after the vblank 2-18 times per 40 s, and each
time the frame slipped by one refresh.

## Decision

- dxgdrm's `atomic_commit` calls `drm_atomic_helper_commit()` as before. If
  the commit is nonblocking and its tail has nothing to wait for, dxgdrm takes
  the queued work back with `cancel_work()` and runs the tail itself, in the
  thread that made the commit.
- "Nothing to wait for" means: no modeset, every plane's fence signalled, and
  the `hw_done` and `flip_done` of the previous commits on the same CRTCs,
  planes and connectors complete.
- The tail is `drm_atomic_helper_commit_tail()` without
  `drm_atomic_helper_wait_for_vblanks()`. That wait would block the caller
  until the next vblank. It keeps old framebuffers pinned while they are
  scanned out. dxgdrm has no `cleanup_fb`, and its planes keep their own
  references to the framebuffers the presenter reads.
- If a kworker took the work first, or the commit has to wait, the kworker
  runs it as before. The helper has already done the checks that return
  `-EBUSY`.

## Consequences

- The tail runs at the compositor's priority. In the same test with KWin's
  threads at `SCHED_RR`, more than 99 % of the flushes ran in KWin's commit
  thread, none came after the vblank, and the frames that slipped went down to
  2-6 per 40 s.
- mutter's KMS thread also runs its tails itself. On GNOME the test showed no
  regression.
- `queue_work()` still wakes a kworker for every commit, which then finds no
  work.
- Blocking commits are unchanged and still wait for the vblank.
