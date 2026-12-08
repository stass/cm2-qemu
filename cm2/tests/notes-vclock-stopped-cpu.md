# Upstream report draft: the round-robin TCG loop enables the virtual clock for a stopped CPU

Status: analysis and a partial check against QEMU 11.1.2; no
deterministic reproducer with an unmodified QEMU yet. Kept for an upstream
report (cm2 `TODO.md`, "QEMU enables the virtual clock for a stopped CPU";
cm2 `docs/design-frontend.md` §6.3).

## The code path (QEMU 11.1.2)

- `pause_all_vcpus()` disables `QEMU_CLOCK_VIRTUAL`
  (`system/cpus.c:649`) and then asks each CPU to stop.
- The round-robin CPU thread (`accel/tcg/tcg-accel-ops-rr.c`, used with
  `-icount` or without MTTCG) calls
  `qemu_clock_enable(QEMU_CLOCK_VIRTUAL, ...)` for a CPU at lines 276-277,
  before it asks `cpu_can_run()` (line 279). A stopped CPU cannot run, so
  the loop moves on, but the clock stays enabled.
- From then on `timerlist_run_timers()` (`util/qemu-timer.c:531`) runs any
  virtual-clock timer that is due, although the VM is stopped. The clock's
  value stands still (`cpu_disable_ticks()`, and the icount warp returns
  early when the VM is not running, `accel/tcg/icount-common.c:303`), so
  only a timer due at the stopped time can fire.
- A timer that calls `cpu_resume()` (`system/cpus.c:624-629`) then clears
  `stop` and `stopped` of a CPU in a stopped VM. The CPU does not execute,
  because `cpu_can_run()` also checks the run state
  (`system/cpus.c:79-82, 333-342`), but its state no longer says
  "paused".

## When the enable happens

A plain `stop` does not leave the clock enabled. Checked on the SS-600MP
model of the cm2-qemu build (which leaves this loop unpatched) with `-icount shift=4,sleep=off,align=off`, by reading
`qemu_clocks[QEMU_CLOCK_VIRTUAL].enabled` with lldb attached to the QEMU
process (2026-10-24, Apple M4 Max, macOS, lldb): 1 while
running, 0 after HMP `stop`.

The reason is the order of the loop. The stop request leaves
`cpu->exit_request` set (`cpu_exit()`). The CPU leaves `tcg_cpu_exec()`
and the loop ends its pass with `cpu` NULL, so the top of the loop
(line 225) does not clear `exit_request`. `rr_wait_io_event()` (line 236)
then handles the stop, and the inner loop breaks at line 271, before the
enable, because `exit_request` is still set.

The pass after that clears `exit_request` (line 225) and sleeps in
`rr_wait_io_event()`. The enable happens when the thread next wakes while
the VM is stopped: when work is queued for the CPU (`async_run_on_cpu()`,
`async_safe_run_on_cpu()`, for example `queue_tb_flush()` from
`accel/tcg/translate-all.c:297`, or a cross-CPU TLB flush in
`accel/tcg/cputlb.c`), or when `cpu->stop` is set again. That matches the
TODO item's "when the CPU thread next wakes".

## What a reproducer needs

1. A stopped VM under the round-robin loop (`-icount`).
2. A wake of the CPU thread while stopped: queued CPU work. No HMP
   command that does this on sparc was found; `system_reset` does not,
   because `tlb_flush()` runs on the caller's thread
   (`accel/tcg/cputlb.c:410-417`). The gdbstub is the next candidate
   (unverified).
3. A virtual-clock timer due at the stopped time, and a way to see that it
   ran before `cont`: a trace event of the device whose timer it is,
   ordered against `runstate_set`. Under `-icount sleep=off` an idle CPU
   warps the clock to the next deadline, so a timer is often due the
   moment the VM stops; that window is racy.

With 1 to 3, the probe above reads 1 after the wake, and the timer's
trace line falls between the two `runstate_set` lines of `stop` and
`cont`.

## Proposed fix

Enable the virtual clock in the round-robin loop only when the CPU can
run, inside the `cpu_can_run()` branch, or skip the enable when
`!runstate_is_running()`. `resume_all_vcpus()` enables the clock when the
VM runs again (`system/cpus.c:680`).
