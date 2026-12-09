# cm2-qemu

A fork of QEMU that lets SunOS 4.1, with the Thinking Machines CM-2 driver
built into its kernel, run on QEMU's SPARCserver 600MP model and reach the
cm2 emulator's FEBI model over a modeled VMEbus. This is the full-system
front end of cm2 (cm2 `docs/design.md` §10.3; the design is cm2
`docs/design-frontend.md`). The changes live apart from cm2 because they
modify QEMU and are licensed as QEMU is; cm2 talks to this QEMU only
through the vme-remote protocol, never by linking. The protocol's
specification is `docs/interop/vme-remote.rst` (commit 7), the normative
copy, which cm2's documents cite.

This directory, `cm2/`, holds what is not QEMU: the build script, the
tests that need a running guest or a vme-remote server, and this README.

## Branches

- `cm2`: QEMU's `master` with the nine commits below on top, then one
  commit that adds this directory. It is rebased onto `master`, never
  merged, so the nine commits stay ready to send upstream.
- `upstream/icount-shift-auto-checks` and
  `upstream/icount-validate-migration`: standalone fixes for qemu-devel
  (below), each one commit on `master`.

## Commits

Commits 1 to 6, 8 and 9 are written for upstream QEMU; commit 7 is
cm2-qemu's own. They carry no `Signed-off-by` line; the sender adds it
when they go to qemu-devel.

1. "target/sparc: report the MXCC stream registers ready":
   reads of the SuperSPARC MXCC stream source and destination registers
   return the stored value with bit 63 set. QEMU performs a stream
   transfer as soon as it is started, so the stream is always ready.
   Without this the SunOS 4.1.4 sun4m kernel spins forever before its
   first block zero, polling bit 63; that the bit means "ready" is an
   inference from that use.
2. "target/sparc: report bus timeouts and errors in the SRMMU fault registers":
   a sparc32 access that fails on the bus sets SFSR's TO bit for a
   timeout (an access no device answered) or BE for a bus error, and SFAR
   holds the access's virtual address (for an MMU-bypass ASI access, its
   32-bit address); a translation fault stores the whole virtual address,
   not its page [Sun-4M System Architecture §4.4].
3. "target/sparc: MMU-bypass ASI accesses are the CPU's own":
   loads and stores through the MMU-bypass ASIs 0x21 to 0x2F are the
   CPU's own accesses [Sun-4M System Architecture §3.2.1]: they carry the
   attributes the CPU's other accesses carry, not those of DMA, and end
   their translation block so a device may read the virtual clock under
   `-icount`. SunOS 4.1.4 reaches the 600MP's VMEbus control register
   through ASI 0x2F.
4. "system/rtc: measure guest RTC writes on the RTC clock":
   a time the guest writes to its RTC is measured against the clock
   `-rtc clock=` names, as reads are, so under `clock=vm` a guest that
   writes back the time it read leaves its clock unchanged, and a run
   under `-icount` is repeatable. The M48T59's stop bit measures on the
   same clock. A qtest covers the write-back.
5. "hw/vme: a VMEbus with timed cycles, and a test slave":
   `hw/vme`, a VMEbus whose cycles have start and completion times on the
   virtual clock, with windows by address modifier, a bus timer, an
   `advance` call to every slave before every cycle and bus reset,
   wired-OR interrupt lines, driven again from the slaves' requests after
   every bus reset, and the acknowledge daisy chain; and `vme-testdev`, a
   slave for tests. The bus's time range ends at 2^62 ns: a cycle that
   would start there ends in a bus error at once, and a bus reset there
   reaches no slave, so every sum of a time and a period, at most 2^60
   ns, fits QEMU's signed clock.
6. "hw/sparc/sun4m: the SPARCserver 600MP's VMEbus interface":
   the 600MP's VMEbus interface (`hw/sparc/sun4m_vme.c`) on the SS-600MP
   machine, with the bus `vme.0` under it: the four master spaces at
   PA<35:32> = 0xA to 0xD, the control and asynchronous fault registers,
   the interrupt vector registers and the seven VME interrupt lines,
   level L on system interrupt bit L-1 [Sun-4M System Architecture
   §5.7.3.1], which raises SPARC level 2, 3, 5, 7, 9, 11 or 13 for levels
   1 to 7 [§6.3]. QEMU's interrupt controller (`slavio_intctl`) does not
   implement the mask bits of 6:0 and keeps them masked; its new property
   `vme-levels`, which only the SS-600MP machine sets, has it implement
   them, so the guest can unmask the VME levels. Only the CPU's own
   accesses, through its MMU or a bypass ASI, make cycles. A read holds
   the CPU until its completion and a write until the one-deep write
   buffer is free; a
   failed write is reported at its completion in VFSR and VFAR with a
   level-15 interrupt. A machine reset resets the bus in its exit phase,
   after the interrupt controller, so no requested level is lost. The
   machine announces the interface in fw_cfg item
   `FW_CFG_ARCH_LOCAL + 3`. A qtest, `sun4m-vme-test`, covers the decode,
   data widths, window checks, timeouts, `advance` and reset order, the
   acknowledge chain and the fault registers, a request's path at each
   level through the interrupt controller to its output for CPU 0, the end of
   the bus's time range, and the masked bits 6:0 of the SS-5 and SS-10.
7. "hw/vme: vme-remote, a VME slave modeled in another program":
   `vme-remote`, a slave that forwards the cycles of one window to a
   program that models the slave, cm2 among them, as the client of the
   vme-remote protocol, version 1.1, which the commit's
   `docs/interop/vme-remote.rst` specifies (cm2
   `docs/design-frontend.md` §6.4 designs the device). It connects
   through a socket character device that is connected when QEMU creates
   it, such as `-chardev socket,id=felink,fd=3` with `-device
   vme-remote,...,chardev=felink`. It needs one CPU and a deterministic
   clock, instruction counting at a fixed rate with `sleep=off`
   (`-icount shift=N,sleep=off`, N from 0 to 10) or the qtest
   accelerator, and refuses to start without them; HELLO reports the
   instruction time, 2^N ns. A snapshot load closes its connection, and
   a QEMU that receives an incoming migration resumes the exchange only
   from a migrated PAUSE. The commit also adds the device's page,
   `docs/system/devices/vme-remote.rst`, a qtest, `vme-remote-test`,
   whose server runs in the test, and a `MAINTAINERS` entry.
8. "hw/sparc/sun4m_iommu: translate to 36-bit physical addresses":
   the sun4m IOMMU translates an IOPTE to its full 36-bit physical
   address, PA<35:12> from the IOPTE's page number. QEMU shifted the page
   number in 32-bit arithmetic, so a DVMA mapping above 4 GiB, such as
   one of the 600MP's VMEbus space, reached PA<31:0> of its page.
   `vme-master`'s DMA cases (`cm2/tests/`) need it to reach the VMEbus
   interface.
9. "target/sparc: LDFSR and STFSR ignore rd on sparc32":
   on a 32-bit CPU, LDFSR and STFSR load and store the FSR whatever
   their rd field holds. QEMU decoded them with the sparc64 encodings,
   in which rd selects LDXFSR and STXFSR, so on sparc32 any rd but 0
   trapped as an illegal instruction. The SPARC V8 manual's definitions
   of the two never use rd (§B.2, §B.5), and it says that fields defined
   to be unused are ignored and do not cause traps (§C.6). That rd is
   such a field is a reading of the manual, which shipped software bears
   out: a Lucid Common Lisp image for SunOS 4, such as *Lisp's, stores
   the FSR with rd = 4 and without the commit dies with SIGILL there.
   Whether the SuperSPARC ignores the field was not checked.
   `sparc-fsr-rd` (`cm2/tests/`) covers it.

The firmware is QEMU's bundled OpenBIOS, unmodified. Its 600MP device
tree lacks the `vme` node SunOS needs and a `disk` alias to boot from;
cm2's launcher adds both through the NVRAM script (`-prom-env nvramrc=...`;
cm2 `research/qemu/nvramrc-600mp.sh`).

## Building

```sh
cm2/build.sh BUILDDIR PREFIX
```

`build.sh` configures this tree in `BUILDDIR` with only the sparc system
target and builds `qemu-system-sparc` and `qemu-img`. It then installs
them as a cm2-qemu installation (cm2 `docs/design-frontend.md` §7.4) in
`PREFIX`, which must not exist and receives nothing else:

| File | Contents |
|---|---|
| `bin/qemu-system-sparc` | this tree's QEMU |
| `bin/qemu-img` | `qemu-img` from the same tree |
| `share/cm2-qemu/openbios-sparc32` | the OpenBIOS QEMU bundles, unmodified |
| `share/cm2-qemu/vme-remote.rst` | the vme-remote protocol's specification, `docs/interop/vme-remote.rst` |
| `share/cm2-qemu/REVISION` | the cm2-qemu revision, on one line |

The revision is the tree's commit hash, as `git describe --always
--dirty` gives it with tags ignored, so a checkout that differs from its
commit is marked `-dirty`; it is `unknown` outside a git checkout. QEMU is
configured with the package version `cm2-qemu REVISION`
(`--with-pkgversion`), which `-version` prints and vme-remote names in its
HELLO's version string, `QEMU VERSION (cm2-qemu REVISION)`. QEMU is
configured for `PREFIX`, relocatable, with `share/cm2-qemu` as its data
directory (`--with-suffix=cm2-qemu`), which it locates relative to its
own binary: the installation can be moved, and its QEMU finds the
firmware by name, as QEMU's qtests expect. cm2's launcher is given the
installation's directory and passes the firmware's real path with
`-bios`, so its QEMU never looks the firmware up by name (cm2
`docs/design-frontend.md` §6.8). The installation is assembled beside
`PREFIX` and renamed to it at the end, so `PREFIX` only ever appears
complete. The binaries record the absolute paths of `BUILDDIR` and
`PREFIX`, as every QEMU build does.

Besides QEMU's usual build tools (ninja, meson's Python, pkg-config,
glib), the build needs libslirp (BSD-3-Clause), installed where
`pkg-config` finds it. QEMU is configured with `--enable-slirp`, so its
user-mode network backend (`-netdev user`) is always built; cm2's
launcher attaches it for an optional guest network, and only when asked.

The revision names this tree only. The subprojects configure fetches
into `subprojects/` come from the revisions and hashes their `.wrap`
files pin and are not part of it, so a local edit inside one is not
marked `-dirty`.

## Tests

The commits carry qtests: `sun4m-vme-test` (commit 6), `vme-remote-test`
(commit 7) and a write-back case in `m48t59-test` (commit 4). QEMU's own
suite builds and runs them (`make check-qtest-sparc`), or they are built
in `build.sh`'s build tree and run alone against an installation:

```sh
ninja -C BUILDDIR tests/qtest/sun4m-vme-test \
    tests/qtest/vme-remote-test tests/qtest/m48t59-test
QTEST_QEMU_BINARY=PREFIX/bin/qemu-system-sparc \
    BUILDDIR/tests/qtest/sun4m-vme-test
QTEST_QEMU_BINARY=PREFIX/bin/qemu-system-sparc \
    BUILDDIR/tests/qtest/vme-remote-test
QTEST_QEMU_BINARY=PREFIX/bin/qemu-system-sparc \
    BUILDDIR/tests/qtest/m48t59-test
```

`cm2/tests/` holds the tests that need a running guest or a vme-remote
server (cm2 `docs/design-frontend.md` §11.5). They boot OpenBIOS on the
SS-600MP model and drive it from its Forth prompt or its NVRAM script,
and play the server's side of the vme-remote protocol, the side cm2
plays, with a Ruby server (`cm2/tests/lib/vme_remote.rb`) that checks
every frame QEMU sends. QEMU reaches it as cm2's launcher connects it,
through `-chardev socket,id=felink,fd=3`:

```sh
ruby cm2/tests/run-tests.rb -q PREFIX/bin/qemu-system-sparc -s . [TEST ...]
```

`-q` may also name the `qemu-system-sparc` of a build tree, which finds
the firmware in the tree. `-l` lists the tests. `-s`, this source tree,
is needed only by `resume-callers`, which compares the places that can
resume a CPU, counted line by line, with the list recorded in
`cm2/tests/resume-callers.txt`; a rebase onto a newer `master` that
changes them fails it until the changes are reviewed and recorded
(`RECORD=1` prints the current list). `remote-hello-version` checks
that HELLO's version string is what `-version` prints, and when QEMU is
in an installation, that it names the installation's `REVISION`, which
an installation must have. `remote-monitor-ops` and `remote-loadvm` make
a snapshot disk with the `qemu-img` that `QEMU_IMG` names, else the one
beside QEMU, else the `PATH`'s. `remote-time-limit` turns QEMU's clock
back under a live exchange with QMP's `xen-load-devices-state`, which
QEMU follows with an assertion failure outside Xen
(`yank_unregister_instance()`); the test is skipped when QEMU aborts
there. Every QEMU a test starts is killed when the test ends, and ends
with the harness (`-run-with exit-with-parent=on`); `KEEP=1` keeps each
run's directory (console transcript, QEMU log), `VERBOSE=1` prints
backtraces. The suite takes about six minutes, most of it the 200 rounds
of `remote-pause-reset`; `PAUSE_RESET_ROUNDS`, `HOLD_CONT_PAIRS` (1,000
stop-and-cont pairs in `hold-cont`) and `BYE_BOUND_ROUNDS` (40 quits in
`remote-bye-bound`) shorten a run. The tests use Ruby's standard library
only.

## Standalone upstream fixes

Two fixes to QEMU found while building the front end are kept for
qemu-devel on their own branches, each one commit on upstream QEMU's
`master`, independent of each other and of this fork's `master`. Each carries a
functional test (`tests/functional/generic`) that fails without its fix.
cm2 does not need them, and this fork's `master` does not hold them. They
carry no `Signed-off-by` line; the sender adds it.

- `upstream/icount-shift-auto-checks`: QEMU refuses `-icount
  shift=auto,sleep=off` and `-icount shift=auto,align=on`, as its
  documentation says. The checks existed but tested the options'
  globals before they were set.
- `upstream/icount-validate-migration`: an incoming migration stream or
  snapshot fails to load if its icount state would make QEMU's clock
  arithmetic undefined behaviour in C: a shift outside 0 to 10, the range
  `-icount` accepts, a negative instruction count, or a count or bias for
  which the clock, `bias + (count << shift)`, overflows a signed 64-bit
  integer.

## License

`cm2/build.sh`, the commits and the tests are GPL-2.0-or-later; each new
source file says so in its SPDX line. The files the commits change keep
their own licenses, and this QEMU as a whole is distributed under
GPL-2.0, as QEMU's `COPYING` states.
