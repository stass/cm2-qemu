/*
 * VMEbus backplane model
 *
 * A VMEbus (ANSI/VITA 1, "VMEbus Specification" rev. C.1) with one master,
 * the bridge that creates the bus, and slave devices plugged into slots 2
 * to 21.  Slot 1 is the system controller, which on the machines modeled
 * here is the bridge's own board: it runs the bus timer and starts the
 * interrupt acknowledge daisy chain.
 *
 * Every cycle has a start and a completion time on QEMU_CLOCK_VIRTUAL.
 * The bus runs one cycle at a time: a cycle starts no earlier than the
 * previous one completed.  A slave sets a cycle's completion; a slave that
 * does not model time leaves it equal to the start, and the bus then
 * behaves like a plain bus.  A cycle no slave answers ends when the bus
 * timer expires.  Whether and how the bridge makes the CPU wait for a
 * completion is the bridge's business.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_VME_VME_H
#define HW_VME_VME_H

#include "hw/core/qdev.h"
#include "hw/core/irq.h"
#include "qom/object.h"

#define TYPE_VME_BUS "vme-bus"
OBJECT_DECLARE_SIMPLE_TYPE(VMEBus, VME_BUS)

#define TYPE_VME_SLAVE "vme-slave"
OBJECT_DECLARE_TYPE(VMESlave, VMESlaveClass, VME_SLAVE)

#define VME_FIRST_SLOT          2       /* slot 1 is the system controller */
#define VME_LAST_SLOT           21
#define VME_LEVELS              7       /* interrupt request lines IRQ1-IRQ7 */
#define VME_SLAVE_MAX_WINDOWS   4

/*
 * The bus's time range, in ns of QEMU_CLOCK_VIRTUAL.  Every time the bus
 * hands a slave lies below VME_TIME_LIMIT (2^62 ns, about 146 years), and
 * the bus timer's period lies from 1 to VME_PERIOD_MAX, so a start plus
 * the period, the latest completion a slave may set, stays below 2^63.
 */
#define VME_TIME_LIMIT          (INT64_C(1) << 62)
#define VME_PERIOD_MAX          (INT64_C(1) << 60)

/* The kinds of cycle the bus carries. */
typedef enum VMECycle {
    VME_CYCLE_READ,
    VME_CYCLE_WRITE,
    VME_CYCLE_IACK,
} VMECycle;

/* How a cycle ended. */
typedef enum VMEResult {
    VME_OK,          /* a slave acknowledged the cycle */
    VME_BERR,        /* a slave signalled a bus error */
    VME_TIMEOUT,     /* no slave answered; the bus timer ended the cycle */
} VMEResult;

/* One VME cycle as the bus and its slaves see it. */
typedef struct VMEAccess {
    VMECycle cycle;
    uint8_t am;           /* address modifier 0..63; unused for IACK */
    uint8_t level;        /* IACK: 1..7 */
    uint8_t size;         /* 1, 2 or 4 bytes; 1 for IACK */
    uint32_t addr;        /* VME address, A16/A24/A32 as am implies */
    uint32_t data;        /* write data in; read data or vector out */
    int64_t start;        /* QEMU_CLOCK_VIRTUAL ns, set by the bus */
    int64_t completion;   /* set by the slave or the bus timer, >= start */
    VMEResult result;
} VMEAccess;

/* A range of VME addresses a slave answers, under a set of modifiers. */
typedef struct VMEWindow {
    uint64_t am_mask;     /* bit n set: the window answers modifier n */
    uint32_t base;
    uint32_t size;
} VMEWindow;

struct VMESlave {
    DeviceState parent_obj;

    uint32_t slot;
    VMEWindow windows[VME_SLAVE_MAX_WINDOWS];
    unsigned nwindows;
    uint8_t levels;       /* bit L-1 set: this slave requests IRQ L */
};

struct VMESlaveClass {
    DeviceClass parent_class;

    /* The subclass's own realize; the bus checks the slot around it. */
    DeviceRealize realize;
    /* The bus is about to run a cycle at 'when'; bring timed state up to it. */
    void (*advance)(VMESlave *s, int64_t when);
    /* A read or write cycle the bus decoded to one of this slave's windows. */
    void (*access)(VMESlave *s, VMEAccess *a);
    /* An IACK cycle at a->level reached this slave; return true to claim it. */
    bool (*iack)(VMESlave *s, VMEAccess *a);
    /* SYSRESET asserted at virtual time 'when'. */
    void (*bus_reset)(VMESlave *s, int64_t when);
};

/* For the bridge: whether it is holding its CPU for a cycle to complete. */
typedef bool (*VMEMasterHeldFn)(void *opaque);

struct VMEBus {
    BusState parent_obj;

    VMESlave *slots[VME_LAST_SLOT + 1];  /* realized slaves, by slot */
    int64_t timeout_ns;                  /* the bus timer's period */
    int64_t busy_until;                  /* latest completion of any cycle */
    qemu_irq irq[VME_LEVELS];            /* IRQ1-IRQ7, wired-OR */
    VMEMasterHeldFn master_held;         /* NULL: the master never holds */
    void *master_held_opaque;
};

extern const VMStateDescription vmstate_vme_bus;
extern const VMStateDescription vmstate_vme_slave;

#define VMSTATE_VME_BUS(_field, _state) \
    VMSTATE_STRUCT(_field, _state, 1, vmstate_vme_bus, VMEBus)
#define VMSTATE_VME_SLAVE(_field, _state) \
    VMSTATE_STRUCT(_field, _state, 1, vmstate_vme_slave, VMESlave)

/*
 * For the bridge: create the bus in its parent, with its timer period,
 * from 1 to VME_PERIOD_MAX ns.
 */
void vme_bus_init(VMEBus *bus, size_t bus_size, DeviceState *parent,
                  const char *name, int64_t timeout_ns);
/* For the bridge: where line IRQ 'level' (1..7) goes. */
void vme_bus_connect_irq(VMEBus *bus, unsigned level, qemu_irq irq);
/* For the bridge: how slaves learn whether it is holding its CPU. */
void vme_bus_set_master_held(VMEBus *bus, VMEMasterHeldFn fn, void *opaque);

/*
 * For the bridge: run one cycle, starting at the later of 'now' and the
 * previous cycle's completion.  Fills a->start, a->completion, a->result
 * and, for reads and acknowledges, a->data.  A cycle that would start at
 * or past VME_TIME_LIMIT reaches no slave: it ends at once with VME_BERR,
 * its start and completion both 'now'.
 */
void vme_bus_access(VMEBus *bus, VMEAccess *a, int64_t now);
/*
 * For the bridge: assert SYSRESET at 'when'.  The bus then drives every
 * interrupt line again from the slaves' requests, so a bridge that resets
 * the bus after the interrupt controller has reset (in the exit phase of
 * a machine reset) leaves every requested level asserted.  A reset at or
 * past VME_TIME_LIMIT reaches no slave and only drives the lines again.
 */
void vme_bus_reset(VMEBus *bus, int64_t when);
/* The completion time of the latest cycle. */
int64_t vme_bus_busy_until(VMEBus *bus);
/* The bus timer's period. */
int64_t vme_bus_timeout_ns(VMEBus *bus);
/* Whether the bridge is holding its CPU for a cycle to complete. */
bool vme_bus_master_held(VMEBus *bus);

/* For slaves, at realize. */
void vme_slave_add_window(VMESlave *s, uint64_t am_mask,
                          uint32_t base, uint32_t size, Error **errp);
/* For slaves: request (or stop requesting) interrupt 'level' (1..7). */
void vme_slave_set_irq(VMESlave *s, unsigned level, bool asserted);
/* The bus a slave is plugged into. */
VMEBus *vme_slave_bus(VMESlave *s);

#endif
