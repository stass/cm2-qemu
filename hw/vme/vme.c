/*
 * VMEbus backplane model
 *
 * Source: VMEbus International Trade Association, "VMEbus Specification",
 * rev. C.1 (October 1985), cited below as [VMEC1]:
 *
 *  - address modifiers, their address widths and the reserved codes, which
 *    a slave must not answer: section 2.2.2, Table 2-3 and rule 2.3;
 *  - the bus timer, which ends a cycle no slave answers: sections 2.2.4.4
 *    and 2.3.3;
 *  - the interrupt acknowledge daisy chain, along which an interrupter
 *    answers only at a level it requests and passes the cycle on
 *    otherwise: chapter 4, rule 4.4.  Interrupt lines are wired-OR.
 *
 * Design notes.  The bus keeps its slaves by slot, so slot order (the
 * daisy chain's order) is the array order and a slot is held by one slave.
 * A slave claims its windows at realize; overlap is checked then, once, so
 * every cycle decodes to at most one slave.  Before every cycle and every
 * reset the bus calls each slave's advance method with the cycle's start,
 * so no slave method has to remember to bring its timed state up to date.
 * Every time the bus hands a slave lies below VME_TIME_LIMIT and the timer
 * period is at most VME_PERIOD_MAX, so no time a slave derives from a
 * cycle by adding the period overflows; a cycle that would start at or
 * past the limit, which only a loaded clock or busy-until time can bring
 * about, is refused here, the bus's one admission check.
 * The state of each interrupt line is derived from the slaves' requests
 * whenever one changes, so the lines are wired-OR by construction and
 * nothing about them needs saving.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/vme/vme.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "trace.h"

/* The address widths an address modifier can name [VMEC1 Table 2-3]. */
typedef enum VMEAddressWidth {
    VME_AM_RESERVED,
    VME_A16,
    VME_A24,
    VME_A32,
} VMEAddressWidth;

/*
 * Codes 0x10 to 0x1F are user defined [VMEC1 Table 2-3]; the specification
 * gives them no address width.  The bus treats them as 32-bit addresses so
 * that a window under them is checked against the whole 32-bit space; a
 * slave that gives them another meaning still decodes them itself.
 */
static VMEAddressWidth vme_am_width(unsigned am)
{
    switch (am) {
    case 0x29: case 0x2d:                       /* short */
        return VME_A16;
    case 0x39: case 0x3a: case 0x3b:            /* standard, non-privileged */
    case 0x3d: case 0x3e: case 0x3f:            /* standard, supervisory */
        return VME_A24;
    case 0x09: case 0x0a: case 0x0b:            /* extended, non-privileged */
    case 0x0d: case 0x0e: case 0x0f:            /* extended, supervisory */
        return VME_A32;
    default:
        return am >= 0x10 && am <= 0x1f ? VME_A32 : VME_AM_RESERVED;
    }
}

static uint64_t vme_space_size(VMEAddressWidth width)
{
    switch (width) {
    case VME_A16:
        return 1ULL << 16;
    case VME_A24:
        return 1ULL << 24;
    default:
        return 1ULL << 32;
    }
}

VMEBus *vme_slave_bus(VMESlave *s)
{
    return VME_BUS(qdev_get_parent_bus(DEVICE(s)));
}

static bool vme_window_contains(const VMEWindow *w, unsigned am,
                                uint32_t addr, unsigned size)
{
    return am < 64 && (w->am_mask & (1ULL << am)) &&
           addr >= w->base &&
           (uint64_t)addr + size <= (uint64_t)w->base + w->size;
}

static bool vme_windows_overlap(const VMEWindow *a, const VMEWindow *b)
{
    return (a->am_mask & b->am_mask) &&
           (uint64_t)a->base < (uint64_t)b->base + b->size &&
           (uint64_t)b->base < (uint64_t)a->base + a->size;
}

void vme_slave_add_window(VMESlave *s, uint64_t am_mask,
                          uint32_t base, uint32_t size, Error **errp)
{
    VMEBus *bus = vme_slave_bus(s);
    VMEWindow w = { .am_mask = am_mask, .base = base, .size = size };
    VMEAddressWidth width = VME_AM_RESERVED;
    unsigned am, slot, i;

    if (size == 0 || am_mask == 0) {
        error_setg(errp, "vme: a window needs a size and an address modifier");
        return;
    }
    for (am = 0; am < 64; am++) {
        if (!(am_mask & (1ULL << am))) {
            continue;
        }
        if (vme_am_width(am) == VME_AM_RESERVED) {
            error_setg(errp, "vme: address modifier 0x%02x is reserved", am);
            return;
        }
        if (width != VME_AM_RESERVED && vme_am_width(am) != width) {
            error_setg(errp, "vme: the window's address modifiers name "
                       "different address widths");
            return;
        }
        width = vme_am_width(am);
    }
    if ((uint64_t)base + size > vme_space_size(width)) {
        error_setg(errp, "vme: window 0x%08" PRIx32 "+0x%" PRIx32
                   " extends past its address space", base, size);
        return;
    }
    if (s->nwindows == VME_SLAVE_MAX_WINDOWS) {
        error_setg(errp, "vme: a slave has at most %d windows",
                   VME_SLAVE_MAX_WINDOWS);
        return;
    }

    for (i = 0; i < s->nwindows; i++) {
        if (vme_windows_overlap(&w, &s->windows[i])) {
            error_setg(errp, "vme: the slave's windows overlap");
            return;
        }
    }
    for (slot = VME_FIRST_SLOT; slot <= VME_LAST_SLOT; slot++) {
        VMESlave *other = bus->slots[slot];

        for (i = 0; other && i < other->nwindows; i++) {
            if (vme_windows_overlap(&w, &other->windows[i])) {
                error_setg(errp, "vme: window 0x%08" PRIx32 "+0x%" PRIx32
                           " overlaps a window of the slave in slot %u",
                           base, size, slot);
                return;
            }
        }
    }
    s->windows[s->nwindows++] = w;
}

/* Drive line IRQ 'level' from the requests of every slave on the bus. */
static void vme_bus_update_line(VMEBus *bus, unsigned level)
{
    uint8_t bit = 1u << (level - 1);
    bool asserted = false;
    unsigned slot;

    for (slot = VME_FIRST_SLOT; slot <= VME_LAST_SLOT; slot++) {
        if (bus->slots[slot] && (bus->slots[slot]->levels & bit)) {
            asserted = true;
        }
    }
    qemu_set_irq(bus->irq[level - 1], asserted);
}

void vme_slave_set_irq(VMESlave *s, unsigned level, bool asserted)
{
    uint8_t bit;

    assert(level >= 1 && level <= VME_LEVELS);
    bit = 1u << (level - 1);
    if (asserted) {
        s->levels |= bit;
    } else {
        s->levels &= ~bit;
    }
    trace_vme_slave_set_irq(s->slot, level, asserted);
    vme_bus_update_line(vme_slave_bus(s), level);
}

static void vme_bus_advance(VMEBus *bus, int64_t when)
{
    unsigned slot;

    for (slot = VME_FIRST_SLOT; slot <= VME_LAST_SLOT; slot++) {
        VMESlave *s = bus->slots[slot];

        if (s && VME_SLAVE_GET_CLASS(s)->advance) {
            VME_SLAVE_GET_CLASS(s)->advance(s, when);
        }
    }
}

/* The slave whose window holds every byte of the access, or NULL. */
static VMESlave *vme_bus_decode(VMEBus *bus, const VMEAccess *a)
{
    unsigned slot, i;

    for (slot = VME_FIRST_SLOT; slot <= VME_LAST_SLOT; slot++) {
        VMESlave *s = bus->slots[slot];

        for (i = 0; s && i < s->nwindows; i++) {
            if (vme_window_contains(&s->windows[i], a->am, a->addr, a->size)) {
                return s;
            }
        }
    }
    return NULL;
}

static void vme_bus_timeout(VMEBus *bus, VMEAccess *a)
{
    a->result = VME_TIMEOUT;
    a->completion = a->start + bus->timeout_ns;
}

static void vme_bus_check_completion(VMEBus *bus, const VMEAccess *a)
{
    /* A completion outside this range is a bug in the slave. */
    assert(a->completion >= a->start &&
           a->completion <= a->start + bus->timeout_ns);
}

/* Offer an acknowledge down the daisy chain to the slaves requesting it. */
static void vme_bus_iack(VMEBus *bus, VMEAccess *a)
{
    uint8_t bit = 1u << (a->level - 1);
    unsigned slot;

    for (slot = VME_FIRST_SLOT; slot <= VME_LAST_SLOT; slot++) {
        VMESlave *s = bus->slots[slot];
        VMESlaveClass *k;

        if (!s || !(s->levels & bit)) {
            continue;
        }
        k = VME_SLAVE_GET_CLASS(s);
        a->result = VME_OK;
        a->completion = a->start;
        if (k->iack && k->iack(s, a)) {
            vme_bus_check_completion(bus, a);
            trace_vme_bus_iack(a->level, slot, a->data, a->start,
                               a->completion, a->result);
            return;
        }
    }
    a->data = 0;
    vme_bus_timeout(bus, a);
    trace_vme_bus_iack(a->level, 0, 0, a->start, a->completion, a->result);
}

void vme_bus_access(VMEBus *bus, VMEAccess *a, int64_t now)
{
    VMESlave *s;

    a->start = MAX(now, bus->busy_until);
    if (a->start >= VME_TIME_LIMIT) {
        /* Past the bus's time range: no slave sees it. */
        qemu_log_mask(LOG_GUEST_ERROR, "vme: a cycle at %" PRId64 " ns lies "
                      "past the bus's time range\n", a->start);
        a->start = now;
        a->completion = now;
        a->result = VME_BERR;
        a->data = 0;
        return;
    }
    vme_bus_advance(bus, a->start);

    if (a->cycle == VME_CYCLE_IACK) {
        assert(a->level >= 1 && a->level <= VME_LEVELS);
        vme_bus_iack(bus, a);
    } else {
        assert(a->size == 1 || a->size == 2 || a->size == 4);
        s = vme_bus_decode(bus, a);
        if (s) {
            a->result = VME_OK;
            a->completion = a->start;
            VME_SLAVE_GET_CLASS(s)->access(s, a);
            vme_bus_check_completion(bus, a);
        } else {
            vme_bus_timeout(bus, a);
        }
        if (a->cycle == VME_CYCLE_READ && a->result != VME_OK) {
            a->data = 0;
        }
        trace_vme_bus_access(a->cycle == VME_CYCLE_WRITE, a->am, a->addr,
                             a->size, a->data, s ? s->slot : 0, a->start,
                             a->completion, a->result);
    }
    bus->busy_until = a->completion;
}

void vme_bus_reset(VMEBus *bus, int64_t when)
{
    unsigned slot, level;

    trace_vme_bus_reset(when);
    if (when < VME_TIME_LIMIT) {
        vme_bus_advance(bus, when);
        for (slot = VME_FIRST_SLOT; slot <= VME_LAST_SLOT; slot++) {
            VMESlave *s = bus->slots[slot];

            if (s && VME_SLAVE_GET_CLASS(s)->bus_reset) {
                VME_SLAVE_GET_CLASS(s)->bus_reset(s, when);
            }
        }
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "vme: a bus reset at %" PRId64 " ns "
                      "lies past the bus's time range\n", when);
    }
    /*
     * Slaves signal a request only when it changes, and the controller
     * behind the lines may have reset since: drive every line again.
     */
    for (level = 1; level <= VME_LEVELS; level++) {
        vme_bus_update_line(bus, level);
    }
}

int64_t vme_bus_busy_until(VMEBus *bus)
{
    return bus->busy_until;
}

int64_t vme_bus_timeout_ns(VMEBus *bus)
{
    return bus->timeout_ns;
}

void vme_bus_set_master_held(VMEBus *bus, VMEMasterHeldFn fn, void *opaque)
{
    bus->master_held = fn;
    bus->master_held_opaque = opaque;
}

bool vme_bus_master_held(VMEBus *bus)
{
    return bus->master_held && bus->master_held(bus->master_held_opaque);
}

void vme_bus_init(VMEBus *bus, size_t bus_size, DeviceState *parent,
                  const char *name, int64_t timeout_ns)
{
    assert(timeout_ns > 0 && timeout_ns <= VME_PERIOD_MAX);
    qbus_init(bus, bus_size, TYPE_VME_BUS, parent, name);
    bus->timeout_ns = timeout_ns;
}

void vme_bus_connect_irq(VMEBus *bus, unsigned level, qemu_irq irq)
{
    assert(level >= 1 && level <= VME_LEVELS);
    bus->irq[level - 1] = irq;
}

static void vme_slave_realize(DeviceState *dev, Error **errp)
{
    VMESlave *s = VME_SLAVE(dev);
    VMESlaveClass *k = VME_SLAVE_GET_CLASS(dev);
    VMEBus *bus = vme_slave_bus(s);
    unsigned level;

    ERRP_GUARD();
    if (s->slot < VME_FIRST_SLOT || s->slot > VME_LAST_SLOT) {
        error_setg(errp, "vme: slot must be %d to %d", VME_FIRST_SLOT,
                   VME_LAST_SLOT);
        return;
    }
    if (bus->slots[s->slot]) {
        error_setg(errp, "vme: slot %" PRIu32 " is taken", s->slot);
        return;
    }
    s->nwindows = 0;
    if (k->realize) {
        k->realize(dev, errp);
        if (*errp) {
            return;
        }
    }
    bus->slots[s->slot] = s;
    for (level = 1; level <= VME_LEVELS; level++) {
        vme_bus_update_line(bus, level);
    }
}

static void vme_slave_unrealize(DeviceState *dev)
{
    VMESlave *s = VME_SLAVE(dev);
    VMEBus *bus = vme_slave_bus(s);
    unsigned level;

    bus->slots[s->slot] = NULL;
    for (level = 1; level <= VME_LEVELS; level++) {
        vme_bus_update_line(bus, level);
    }
}

/* The slave's requests are restored; drive the lines from them again. */
static int vme_slave_post_load(void *opaque, int version_id)
{
    VMESlave *s = opaque;
    unsigned level;

    for (level = 1; level <= VME_LEVELS; level++) {
        vme_bus_update_line(vme_slave_bus(s), level);
    }
    return 0;
}

const VMStateDescription vmstate_vme_slave = {
    .name = "vme-slave",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = vme_slave_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(levels, VMESlave),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_vme_bus = {
    .name = "vme-bus",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(busy_until, VMEBus),
        VMSTATE_END_OF_LIST()
    }
};

static const Property vme_slave_properties[] = {
    DEFINE_PROP_UINT32("slot", VMESlave, slot, 0),
};

static void vme_slave_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->bus_type = TYPE_VME_BUS;
    dc->realize = vme_slave_realize;
    dc->unrealize = vme_slave_unrealize;
    device_class_set_props(dc, vme_slave_properties);
}

static const TypeInfo vme_types[] = {
    {
        .name = TYPE_VME_BUS,
        .parent = TYPE_BUS,
        .instance_size = sizeof(VMEBus),
    },
    {
        .name = TYPE_VME_SLAVE,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(VMESlave),
        .class_size = sizeof(VMESlaveClass),
        .class_init = vme_slave_class_init,
        .abstract = true,
    },
};

DEFINE_TYPES(vme_types)
