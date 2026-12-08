/*
 * Sun4m VMEbus interface, as on the SPARCserver 600MP
 *
 * The CPU side of the 600MP's VMEbus interface: the master port, which
 * turns CPU loads and stores in physical spaces 0xA to 0xD into VME
 * cycles, its control and asynchronous fault registers, its interrupt
 * vector registers, and the VME interrupt lines.  The bus itself is a
 * VMEBus (hw/vme) named "vme.0", whose only master this device is.
 *
 * Sources:
 *  [S4MARCH] Sun Microsystems, "Sun-4M System Architecture", spec.
 *            950-1373-01 rev. 50 (19 July 1991): sections 3.2.1 (physical
 *            spaces), 5.6 (VMEbus interface registers), 5.7.3.1 and 6.3
 *            (interrupts), 9.5 (VME address decode and data widths), 10.4
 *            (DVMA cannot reach VME space).
 *  [VMEIG]   Sun Microsystems, "SPARCsystem 600MP VMEbus Implementation
 *            Guide", part 800-6738-11 rev. A (August 1992): p. 4 (spaces),
 *            p. 8 (address decode, 204.8 us master timeout, write buffer),
 *            pp. 13-14 (interrupt acknowledge), p. 15 (at most 4 bytes per
 *            cycle), p. 26 (control space map), p. 46 (write buffer).
 *
 * Physical address map:
 *
 *   0xA_0000_0000..0xD_FFFF_FFFF  VME, user D16, user D32, supervisor D16,
 *                                 supervisor D32.  PA<31:0> selects the
 *                                 address width: 0xFFFFxxxx is A16,
 *                                 0xFFxxxxxx otherwise A24, the rest A32.
 *   0xF_D000_0000..0xF_D000_000F  interrupt vector registers: a one-byte
 *                                 read with A<0> set runs an acknowledge
 *                                 cycle at level A<3:1>
 *   0xF_DF00_0000..0xF_DF00_FFFF  I/O cache tags and data (read as 0)
 *   0xF_DF01_0000                 control register: C, S, L, R, IMPL
 *   0xF_DF01_0004                 asynchronous fault address (VFAR)
 *   0xF_DF01_0008                 asynchronous fault status (VFSR)
 *   0xF_DF02_0000..0xF_DF02_7FFF  I/O cache flush (writes ignored)
 *
 * Only the CPU's own accesses make bus cycles [S4MARCH 10.4].  Every
 * handler first checks the transaction attributes: the CPU's loads, stores
 * and instruction fetches through its MMU carry attributes that the TLB
 * fill stored, all deliberately clear, and so do its loads and stores
 * through the MMU-bypass ASIs [S4MARCH 3.2.1]; a debugger's accesses are
 * marked debug, and every other master (DMA, the MMU's table walks, the
 * monitor's physical-memory commands) passes unspecified attributes.
 * Anything but the CPU ends in a bus error with no cycle.
 * Under the qtest accelerator, which runs no guest code, every access but
 * a debugger's stands for the CPU's.
 *
 * Time.  The bus gives each cycle a completion time.  For a read or an
 * acknowledge the interface holds the CPU until that time; for a write it
 * holds the CPU only until the one-deep write buffer is free, which is the
 * previous cycle's completion, the bus's busy_until [VMEIG pp. 8, 46].  A
 * write that ends in an error is reported asynchronously at its
 * completion, in VFSR and VFAR with a level-15 interrupt [S4MARCH 5.6.3].
 * A hold pauses the CPU (cpu_pause) and a virtual-clock timer resumes it.
 * A hold never changes whether the VM runs: the timer resumes the CPU only
 * while the VM runs, and when the VM starts, a held CPU is paused again
 * before it runs an instruction.  An instruction fetch from VME space is a
 * read like any other; when it is held, the CPU fetches the instruction
 * again after the hold.
 *
 * Inferences, where no source says: an access of 8 bytes, or of 4 bytes
 * to a 16-bit space, ends like a bus error; an acknowledge read with A<0>
 * clear, of level 0 or of another width ends in a bus error with no cycle;
 * IMPL reads as 0; a write that changes R from 0 to 1 resets the bus once;
 * the interface drives SYSRESET on a system reset.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/vme/vme.h"
#include "migration/vmstate.h"
#include "system/qtest.h"
#include "system/runstate.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_SUN4M_VME "sun4m-vme"
OBJECT_DECLARE_SIMPLE_TYPE(Sun4mVMEState, SUN4M_VME)

#define SUN4M_VME_TIMEOUT_NS    204800      /* [VMEIG p. 8] */
#define SUN4M_VME_MAX_CPUS      16

#define VME_CTL_SIZE            0x28000     /* to PA 0xF_DF02_7FFF */
#define VME_REG_CONTROL         0x10000
#define VME_REG_VFAR            0x10004
#define VME_REG_VFSR            0x10008
#define VME_IACK_SIZE           0x10
#define VME_SPACE_SIZE          0x100000000ULL
#define VME_NSPACES             4

/* Control register [S4MARCH 5.6.1]. */
#define VME_CTL_C               (1u << 31)  /* I/O cache enable */
#define VME_CTL_S               (1u << 30)  /* slave port enable */
#define VME_CTL_L               (1u << 29)  /* loopback */
#define VME_CTL_R               (1u << 28)  /* reset VMEbus */
#define VME_CTL_STORED          (VME_CTL_C | VME_CTL_S | VME_CTL_L | VME_CTL_R)

/* Asynchronous fault status register [S4MARCH 5.6.3.1]. */
#define VFSR_SIZ_SHIFT          29          /* 000 4 bytes, 001 1, 010 2 */
#define VFSR_TO                 (1u << 28)
#define VFSR_BERR               (1u << 27)
#define VFSR_ERR                (1u << 25)
#define VFSR_S                  (1u << 24)
#define VFSR_ME                 (1u << 23)

/* One VME master space and its place in the physical address map. */
typedef struct Sun4mVMESpace {
    MemoryRegion mr;
    Sun4mVMEState *vme;
    bool supervisor;            /* spaces 0xC and 0xD */
    bool d32;                   /* spaces 0xB and 0xD */
} Sun4mVMESpace;

/* A CPU held until a time. */
typedef struct Sun4mVMEHold {
    int cpu_index;
    bool pending;
    int64_t until;
    QEMUTimer *timer;
} Sun4mVMEHold;

struct Sun4mVMEState {
    SysBusDevice parent_obj;

    MemoryRegion ctl;
    MemoryRegion iack;
    Sun4mVMESpace space[VME_NSPACES];
    VMEBus bus;
    qemu_irq vme_irq[VME_LEVELS];  /* IRQ1-IRQ7 to the interrupt controller */
    qemu_irq async_irq;            /* the level-15 source (V) */

    uint32_t control;
    uint32_t vfar;
    uint32_t vfsr;

    /* The one write error whose completion has not come yet. */
    bool err_pending;
    int64_t err_due;
    uint32_t err_status;        /* VFSR's SIZ, TO or BERR, and S */
    uint32_t err_addr;          /* PA<31:0> */
    QEMUTimer *err_timer;

    Sun4mVMEHold holds[SUN4M_VME_MAX_CPUS];
};

static int64_t sun4m_vme_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* When a bus cycle asked for now would start: when the bus is free. */
static int64_t sun4m_vme_cycle_start(Sun4mVMEState *s, int64_t now)
{
    return MAX(now, vme_bus_busy_until(&s->bus));
}

/*
 * The one predicate that decides whether an access may act: true only for
 * the CPU's own accesses (header comment).
 */
static bool sun4m_vme_from_cpu(const char *region, hwaddr addr,
                               MemTxAttrs attrs)
{
    if (!attrs.debug && (qtest_enabled() || !attrs.unspecified)) {
        return true;
    }
    trace_sun4m_vme_refused(region, addr, attrs.unspecified, attrs.debug);
    qemu_log_mask(LOG_GUEST_ERROR, "sun4m-vme: %s access at 0x%" HWADDR_PRIx
                  " by a master other than the CPU refused\n", region, addr);
    return false;
}

/*
 * Hold the CPU making the current access until 'until' on the virtual
 * clock.  Called from an MMIO handler on the CPU's own thread, cpu_pause()
 * stops the CPU once the current instruction completes.  Without a
 * current CPU (qtest) nothing is held.
 *
 * 'fault' says the access returns an error.  With the MMU enabled and not
 * in no-fault mode the CPU then traps (sparc_cpu_do_transaction_failed),
 * and TCG, unwinding to the faulting instruction, takes back the
 * instructions it had counted for it: under icount the clock steps back
 * by one instruction.  So a fault that completes now is held too, and the
 * trap handler's first instruction runs at the completion, as after any
 * other hold.  Without the trap (MMU off, or no-fault mode) the clock
 * does not step back, and such a hold ends at once: it costs no virtual
 * time and changes nothing.
 */
static void sun4m_vme_hold(Sun4mVMEState *s, int64_t until, bool fault)
{
    CPUState *cpu = current_cpu;
    int64_t now = sun4m_vme_now();
    Sun4mVMEHold *h;

    if (!cpu || until < now || (until == now && !fault)) {
        return;
    }
    assert(cpu->cpu_index < SUN4M_VME_MAX_CPUS);
    h = &s->holds[cpu->cpu_index];
    h->pending = true;
    h->until = until;
    timer_mod(h->timer, until);
    trace_sun4m_vme_hold(cpu->cpu_index, until);
    cpu_pause(cpu);
}

/*
 * The hold's time has come.  A stopped VM can still run a virtual-clock
 * timer; the CPU then stays stopped, and QEMU resumes it with the others
 * when the VM starts.
 */
static void sun4m_vme_hold_expired(void *opaque)
{
    Sun4mVMEHold *h = opaque;

    h->pending = false;
    if (runstate_is_running()) {
        cpu_resume(qemu_get_cpu(h->cpu_index));
    }
}

static void sun4m_vme_repause(CPUState *cpu, run_on_cpu_data data)
{
    Sun4mVMEHold *h = data.host_ptr;

    if (h->pending) {
        cpu_pause(cpu);
    }
}

/*
 * The VM starts.  QEMU runs this before it resumes the CPUs, and a CPU
 * runs queued work before any instruction, so a held CPU stays held.
 */
static void sun4m_vme_vm_state_change(void *opaque, bool running,
                                      RunState state)
{
    Sun4mVMEState *s = opaque;
    int i;

    if (!running) {
        return;
    }
    for (i = 0; i < SUN4M_VME_MAX_CPUS; i++) {
        if (s->holds[i].pending) {
            async_run_on_cpu(qemu_get_cpu(i), sun4m_vme_repause,
                             RUN_ON_CPU_HOST_PTR(&s->holds[i]));
        }
    }
}

/*
 * Whether a CPU is held, for the bus's slaves: a hold's end resumes the
 * CPU, so a slave that pauses the CPU itself must do so only while no
 * hold is pending, or the hold's end would undo its pause.
 */
static bool sun4m_vme_holding(void *opaque)
{
    Sun4mVMEState *s = opaque;
    int i;

    for (i = 0; i < SUN4M_VME_MAX_CPUS; i++) {
        if (s->holds[i].pending) {
            return true;
        }
    }
    return false;
}

static void sun4m_vme_cancel_holds(Sun4mVMEState *s)
{
    int i;

    for (i = 0; i < SUN4M_VME_MAX_CPUS; i++) {
        s->holds[i].pending = false;
        timer_del(s->holds[i].timer);
    }
}

/* Capture an error in VFSR and VFAR, or note that another one occurred. */
static void sun4m_vme_capture_error(Sun4mVMEState *s, uint32_t status,
                                    uint32_t addr)
{
    trace_sun4m_vme_async_error(status, addr, (s->vfsr & VFSR_ERR) != 0);
    if (s->vfsr & VFSR_ERR) {
        s->vfsr |= VFSR_ME;
        return;
    }
    s->vfsr = status | VFSR_ERR;
    s->vfar = addr;
    qemu_irq_raise(s->async_irq);
}

/* Report the pending write error if its completion is due by 't'. */
static void sun4m_vme_apply_due_error(Sun4mVMEState *s, int64_t t)
{
    if (s->err_pending && s->err_due <= t) {
        s->err_pending = false;
        timer_del(s->err_timer);
        sun4m_vme_capture_error(s, s->err_status, s->err_addr);
    }
}

static void sun4m_vme_err_timer_cb(void *opaque)
{
    Sun4mVMEState *s = opaque;

    sun4m_vme_apply_due_error(s, sun4m_vme_now());
}

/*
 * A write cycle ended in an error: report it at its completion.  Every
 * access applies a due error before its cycle starts, and a cycle starts
 * no earlier than the previous completion, so the slot is free here.
 */
static void sun4m_vme_post_write_error(Sun4mVMEState *s, const VMEAccess *a,
                                       uint32_t pa, bool supervisor,
                                       int64_t now)
{
    uint32_t siz = a->size == 4 ? 0 : a->size == 1 ? 1 : 2;
    uint32_t status = siz << VFSR_SIZ_SHIFT |
                      (a->result == VME_TIMEOUT ? VFSR_TO : VFSR_BERR) |
                      (supervisor ? VFSR_S : 0);

    assert(!s->err_pending);
    if (a->completion <= now) {
        sun4m_vme_capture_error(s, status, pa);
        return;
    }
    s->err_pending = true;
    s->err_due = a->completion;
    s->err_status = status;
    s->err_addr = pa;
    timer_mod(s->err_timer, a->completion);
}

static MemTxResult sun4m_vme_result(VMEResult r)
{
    switch (r) {
    case VME_OK:
        return MEMTX_OK;
    case VME_BERR:
        return MEMTX_ERROR;
    default:
        return MEMTX_DECODE_ERROR;
    }
}

/*
 * The address modifier and VME address of PA<31:0> [S4MARCH 9.5; VMEIG
 * p. 8].
 */
static void sun4m_vme_decode(const Sun4mVMESpace *sp, uint32_t pa,
                             VMEAccess *a)
{
    if (pa >= 0xffff0000u) {
        a->am = sp->supervisor ? 0x2d : 0x29;       /* A16 */
        a->addr = pa & 0xffff;
    } else if (pa >= 0xff000000u) {
        a->am = sp->supervisor ? 0x3d : 0x39;       /* A24 */
        a->addr = pa & 0xffffff;
    } else {
        a->am = sp->supervisor ? 0x0d : 0x09;       /* A32 */
        a->addr = pa;
    }
}

/*
 * A CPU load or store in one of the four VME spaces: one bus cycle, then
 * a hold until the read's completion or until the write buffer is free.
 */
static MemTxResult sun4m_vme_space_access(Sun4mVMESpace *sp, hwaddr addr,
                                          uint64_t *data, unsigned size,
                                          bool write, MemTxAttrs attrs)
{
    Sun4mVMEState *s = sp->vme;
    VMEAccess a = {
        .cycle = write ? VME_CYCLE_WRITE : VME_CYCLE_READ,
        .size = size,
        .data = write ? *data : 0,
    };
    int64_t now;

    if (!write) {
        *data = 0;
    }
    if (!sun4m_vme_from_cpu(memory_region_name(&sp->mr), addr, attrs)) {
        return MEMTX_ERROR;
    }
    if (size > 4 || (size == 4 && !sp->d32)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sun4m-vme: %u-byte access to %s "
                      "at 0x%" HWADDR_PRIx "\n", size,
                      memory_region_name(&sp->mr), addr);
        return MEMTX_ERROR;
    }

    sun4m_vme_decode(sp, addr, &a);
    now = sun4m_vme_now();
    sun4m_vme_apply_due_error(s, sun4m_vme_cycle_start(s, now));
    vme_bus_access(&s->bus, &a, now);
    if (a.result == VME_TIMEOUT) {
        qemu_log_mask(LOG_GUEST_ERROR, "sun4m-vme: %s of %u bytes, am 0x%02x "
                      "address 0x%08x, timed out\n", write ? "write" : "read",
                      size, a.am, a.addr);
    }

    if (write) {
        sun4m_vme_hold(s, a.start, false);
        if (a.result != VME_OK) {
            sun4m_vme_post_write_error(s, &a, addr, sp->supervisor, now);
        }
        return MEMTX_OK;
    }
    sun4m_vme_hold(s, a.completion, a.result != VME_OK);
    *data = a.data;
    return sun4m_vme_result(a.result);
}

static MemTxResult sun4m_vme_space_read(void *opaque, hwaddr addr,
                                        uint64_t *data, unsigned size,
                                        MemTxAttrs attrs)
{
    return sun4m_vme_space_access(opaque, addr, data, size, false, attrs);
}

static MemTxResult sun4m_vme_space_write(void *opaque, hwaddr addr,
                                         uint64_t data, unsigned size,
                                         MemTxAttrs attrs)
{
    return sun4m_vme_space_access(opaque, addr, &data, size, true, attrs);
}

static const MemoryRegionOps sun4m_vme_space_ops = {
    .read_with_attrs = sun4m_vme_space_read,
    .write_with_attrs = sun4m_vme_space_write,
    .endianness = DEVICE_BIG_ENDIAN,
    /* 8-byte accesses reach the handler, which refuses them. */
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/*
 * A read of the interrupt vector registers: an acknowledge cycle at level
 * A<3:1> when A<0> is set and the read is one byte wide [S4MARCH 5.6.2].
 */
static MemTxResult sun4m_vme_iack_read(void *opaque, hwaddr addr,
                                       uint64_t *data, unsigned size,
                                       MemTxAttrs attrs)
{
    Sun4mVMEState *s = opaque;
    VMEAccess a = {
        .cycle = VME_CYCLE_IACK,
        .size = 1,
        .level = (addr >> 1) & 7,
    };
    int64_t now;

    *data = 0;
    if (!sun4m_vme_from_cpu("vme.iack", addr, attrs)) {
        return MEMTX_ERROR;
    }
    if (size != 1 || !(addr & 1) || a.level == 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "sun4m-vme: %u-byte read of the "
                      "interrupt vector registers at 0x%" HWADDR_PRIx
                      " makes no acknowledge cycle\n", size, addr);
        return MEMTX_ERROR;
    }

    now = sun4m_vme_now();
    sun4m_vme_apply_due_error(s, sun4m_vme_cycle_start(s, now));
    vme_bus_access(&s->bus, &a, now);
    if (a.result == VME_TIMEOUT) {
        qemu_log_mask(LOG_GUEST_ERROR, "sun4m-vme: acknowledge at level %u "
                      "claimed by no slave\n", a.level);
    }
    sun4m_vme_hold(s, a.completion, a.result != VME_OK);
    *data = a.data;
    return sun4m_vme_result(a.result);
}

static MemTxResult sun4m_vme_iack_write(void *opaque, hwaddr addr,
                                        uint64_t data, unsigned size,
                                        MemTxAttrs attrs)
{
    qemu_log_mask(LOG_GUEST_ERROR, "sun4m-vme: write to the interrupt vector "
                  "registers at 0x%" HWADDR_PRIx "\n", addr);
    return MEMTX_ERROR;
}

static const MemoryRegionOps sun4m_vme_iack_ops = {
    .read_with_attrs = sun4m_vme_iack_read,
    .write_with_attrs = sun4m_vme_iack_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * A read of VFSR waits for the write buffer [S4MARCH 5.6.3]: it returns
 * the register as it is when the bus is free, with any error that has
 * completed by then.
 */
static uint32_t sun4m_vme_read_vfsr(Sun4mVMEState *s)
{
    int64_t t = sun4m_vme_cycle_start(s, sun4m_vme_now());

    sun4m_vme_apply_due_error(s, t);
    sun4m_vme_hold(s, t, false);
    return s->vfsr;
}

static MemTxResult sun4m_vme_ctl_read(void *opaque, hwaddr addr,
                                      uint64_t *data, unsigned size,
                                      MemTxAttrs attrs)
{
    Sun4mVMEState *s = opaque;

    *data = 0;
    if (!sun4m_vme_from_cpu("vme.control", addr, attrs)) {
        return MEMTX_ERROR;
    }
    sun4m_vme_apply_due_error(s, sun4m_vme_now());
    switch (addr) {
    case VME_REG_CONTROL:
        *data = s->control;             /* IMPL, bits 3:0, reads as 0 */
        break;
    case VME_REG_VFAR:
        *data = s->vfar;
        break;
    case VME_REG_VFSR:
        *data = sun4m_vme_read_vfsr(s);
        break;
    default:
        break;                          /* I/O cache ranges read as 0 */
    }
    trace_sun4m_vme_reg_read(addr, *data);
    return MEMTX_OK;
}

static MemTxResult sun4m_vme_ctl_write(void *opaque, hwaddr addr,
                                       uint64_t data, unsigned size,
                                       MemTxAttrs attrs)
{
    Sun4mVMEState *s = opaque;
    uint32_t old;

    if (!sun4m_vme_from_cpu("vme.control", addr, attrs)) {
        return MEMTX_ERROR;
    }
    trace_sun4m_vme_reg_write(addr, data);
    sun4m_vme_apply_due_error(s, sun4m_vme_now());
    switch (addr) {
    case VME_REG_CONTROL:
        old = s->control;
        s->control = data & VME_CTL_STORED;
        if (!(old & VME_CTL_R) && (s->control & VME_CTL_R)) {
            vme_bus_reset(&s->bus, sun4m_vme_now());
        }
        break;
    case VME_REG_VFSR:
        /* Clear, unfreeze VFSR and VFAR, release the level-15 source. */
        s->vfsr = 0;
        qemu_irq_lower(s->async_irq);
        break;
    default:
        break;                          /* VFAR is read-only; cache ranges */
    }
    return MEMTX_OK;
}

static const MemoryRegionOps sun4m_vme_ctl_ops = {
    .read_with_attrs = sun4m_vme_ctl_read,
    .write_with_attrs = sun4m_vme_ctl_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* A bus interrupt line changed: pass it to the interrupt controller. */
static void sun4m_vme_bus_irq(void *opaque, int n, int level)
{
    Sun4mVMEState *s = opaque;

    qemu_set_irq(s->vme_irq[n], level);
}

static void sun4m_vme_reset_hold(Object *obj, ResetType type)
{
    Sun4mVMEState *s = SUN4M_VME(obj);

    s->control = 0;             /* cleared by power-on reset [S4MARCH 5.6.1] */
    s->vfar = 0;
    s->vfsr = 0;
    s->err_pending = false;
    timer_del(s->err_timer);
    qemu_irq_lower(s->async_irq);
    /* The reset discards the instruction a held CPU was in. */
    sun4m_vme_cancel_holds(s);
}

/*
 * SYSRESET, in the exit phase: every device, the interrupt controller
 * included, has reset by now, so the levels the slaves request after the
 * bus reset reach the controller and stay asserted.
 */
static void sun4m_vme_reset_exit(Object *obj, ResetType type)
{
    Sun4mVMEState *s = SUN4M_VME(obj);

    vme_bus_reset(&s->bus, sun4m_vme_now());
}

static void sun4m_vme_realize(DeviceState *dev, Error **errp)
{
    Sun4mVMEState *s = SUN4M_VME(dev);
    MachineState *ms = MACHINE(qdev_get_machine());
    int i;

    if (ms->smp.max_cpus > SUN4M_VME_MAX_CPUS) {
        error_setg(errp, "sun4m-vme: at most %d CPUs", SUN4M_VME_MAX_CPUS);
        return;
    }
    for (i = 0; i < SUN4M_VME_MAX_CPUS; i++) {
        s->holds[i].cpu_index = i;
        s->holds[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                         sun4m_vme_hold_expired, &s->holds[i]);
    }
    s->err_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sun4m_vme_err_timer_cb, s);
    qemu_add_vm_change_state_handler(sun4m_vme_vm_state_change, s);
}

static void sun4m_vme_init(Object *obj)
{
    Sun4mVMEState *s = SUN4M_VME(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    DeviceState *dev = DEVICE(obj);
    static const char *const names[VME_NSPACES] = {
        "vme.user-d16", "vme.user-d32", "vme.super-d16", "vme.super-d32",
    };
    unsigned i;

    memory_region_init_io(&s->ctl, obj, &sun4m_vme_ctl_ops, s, "vme.control",
                          VME_CTL_SIZE);
    sysbus_init_mmio(sbd, &s->ctl);
    memory_region_init_io(&s->iack, obj, &sun4m_vme_iack_ops, s, "vme.iack",
                          VME_IACK_SIZE);
    sysbus_init_mmio(sbd, &s->iack);
    for (i = 0; i < VME_NSPACES; i++) {
        s->space[i].vme = s;
        s->space[i].supervisor = i >= 2;
        s->space[i].d32 = i & 1;
        memory_region_init_io(&s->space[i].mr, obj, &sun4m_vme_space_ops,
                              &s->space[i], names[i], VME_SPACE_SIZE);
        sysbus_init_mmio(sbd, &s->space[i].mr);
    }

    for (i = 0; i < VME_LEVELS; i++) {
        sysbus_init_irq(sbd, &s->vme_irq[i]);
    }
    sysbus_init_irq(sbd, &s->async_irq);

    vme_bus_init(&s->bus, sizeof(s->bus), dev, "vme.0", SUN4M_VME_TIMEOUT_NS);
    vme_bus_set_master_held(&s->bus, sun4m_vme_holding, s);
    qdev_init_gpio_in_named(dev, sun4m_vme_bus_irq, "vme-irq", VME_LEVELS);
    for (i = 0; i < VME_LEVELS; i++) {
        vme_bus_connect_irq(&s->bus, i + 1,
                            qdev_get_gpio_in_named(dev, "vme-irq", i));
    }
}

static const VMStateDescription vmstate_sun4m_vme_hold = {
    .name = "sun4m-vme-hold",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(pending, Sun4mVMEHold),
        VMSTATE_INT64(until, Sun4mVMEHold),
        VMSTATE_TIMER_PTR(timer, Sun4mVMEHold),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sun4m_vme = {
    .name = TYPE_SUN4M_VME,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(control, Sun4mVMEState),
        VMSTATE_UINT32(vfar, Sun4mVMEState),
        VMSTATE_UINT32(vfsr, Sun4mVMEState),
        VMSTATE_BOOL(err_pending, Sun4mVMEState),
        VMSTATE_INT64(err_due, Sun4mVMEState),
        VMSTATE_UINT32(err_status, Sun4mVMEState),
        VMSTATE_UINT32(err_addr, Sun4mVMEState),
        VMSTATE_TIMER_PTR(err_timer, Sun4mVMEState),
        VMSTATE_STRUCT_ARRAY(holds, Sun4mVMEState, SUN4M_VME_MAX_CPUS, 1,
                             vmstate_sun4m_vme_hold, Sun4mVMEHold),
        VMSTATE_VME_BUS(bus, Sun4mVMEState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun4m_vme_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = sun4m_vme_realize;
    rc->phases.hold = sun4m_vme_reset_hold;
    rc->phases.exit = sun4m_vme_reset_exit;
    dc->vmsd = &vmstate_sun4m_vme;
    dc->desc = "SPARCserver 600MP VMEbus interface";
    dc->user_creatable = false;
}

static const TypeInfo sun4m_vme_types[] = {
    {
        .name = TYPE_SUN4M_VME,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sun4mVMEState),
        .instance_init = sun4m_vme_init,
        .class_init = sun4m_vme_class_init,
    },
};

DEFINE_TYPES(sun4m_vme_types)
