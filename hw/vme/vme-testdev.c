/*
 * VME test slave
 *
 * A slave for tests of the VME bus and of bridges, so they need no real
 * VME board.  It answers one window of RAM, stored in VME byte order (the
 * byte at the lowest address travels on D31-D24 of a 32-bit transfer).
 *
 *  - "delay-ns": every cycle it answers completes this long after its
 *    start; a delay longer than the bus timer's period is a slave that
 *    never answers, and the bus timer ends the cycle.
 *  - "berr-addr": an access containing this address ends in a bus error.
 *  - "irq-level", "vector": a write to the window's last 32-bit word
 *    requests interrupt irq-level, and an acknowledge cycle at that level
 *    returns the vector and releases the request (release on acknowledge,
 *    one of the two policies of the VMEbus specification, chapter 4).  A
 *    bus reset releases it too.
 *  - read-only "accesses": the number of cycles it has answered;
 *    "advances" and "last-advance-ns": how many times the bus has called
 *    its advance method, and with what time the last time;
 *    "last-advance-seq" and "last-reset-seq": when the bus last called its
 *    advance and bus_reset methods, on a counter that every test slave
 *    shares, so a test can see the order in which the bus calls slaves.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "hw/vme/vme.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_VME_TESTDEV "vme-testdev"
OBJECT_DECLARE_SIMPLE_TYPE(VMETestDev, VME_TESTDEV)

#define VME_TESTDEV_NO_BERR UINT64_MAX

/* Counts every advance and bus_reset call, across all test slaves. */
static uint64_t vme_testdev_calls;

struct VMETestDev {
    VMESlave parent_obj;

    /* properties */
    uint32_t base;
    uint32_t size;
    uint64_t am_mask;
    uint64_t delay_ns;
    uint64_t berr_addr;
    uint8_t irq_level;
    uint8_t vector;

    uint8_t *ram;
    uint64_t accesses;
    uint64_t advances;
    int64_t last_advance_ns;
    uint64_t last_advance_seq;
    uint64_t last_reset_seq;
};

/* The time a cycle the device answers ends; false if it never answers. */
static bool vme_testdev_complete(VMETestDev *t, VMEAccess *a)
{
    int64_t timeout = vme_bus_timeout_ns(vme_slave_bus(VME_SLAVE(t)));

    if (t->delay_ns > timeout) {
        a->result = VME_TIMEOUT;
        a->completion = a->start + timeout;
        return false;
    }
    a->completion = a->start + t->delay_ns;
    t->accesses++;
    return true;
}

static void vme_testdev_access(VMESlave *s, VMEAccess *a)
{
    VMETestDev *t = VME_TESTDEV(s);
    uint32_t offset = a->addr - t->base;

    if (!vme_testdev_complete(t, a)) {
        return;
    }
    if (t->berr_addr != VME_TESTDEV_NO_BERR &&
        t->berr_addr >= a->addr && t->berr_addr < (uint64_t)a->addr + a->size) {
        a->result = VME_BERR;
        return;
    }
    if (a->cycle == VME_CYCLE_READ) {
        a->data = ldn_be_p(t->ram + offset, a->size);
        return;
    }
    stn_be_p(t->ram + offset, a->size, a->data);
    if (t->irq_level && offset + a->size == t->size) {
        vme_slave_set_irq(s, t->irq_level, true);
    }
}

static bool vme_testdev_iack(VMESlave *s, VMEAccess *a)
{
    VMETestDev *t = VME_TESTDEV(s);

    if (a->level != t->irq_level) {
        return false;
    }
    if (!vme_testdev_complete(t, a)) {
        return true;
    }
    a->data = t->vector;
    vme_slave_set_irq(s, t->irq_level, false);
    return true;
}

static void vme_testdev_advance(VMESlave *s, int64_t when)
{
    VMETestDev *t = VME_TESTDEV(s);

    t->advances++;
    t->last_advance_ns = when;
    t->last_advance_seq = ++vme_testdev_calls;
}

static void vme_testdev_bus_reset(VMESlave *s, int64_t when)
{
    VMETestDev *t = VME_TESTDEV(s);

    t->last_reset_seq = ++vme_testdev_calls;
    if (t->irq_level) {
        vme_slave_set_irq(s, t->irq_level, false);
    }
}

static void vme_testdev_realize(DeviceState *dev, Error **errp)
{
    VMETestDev *t = VME_TESTDEV(dev);

    ERRP_GUARD();
    if (t->irq_level > VME_LEVELS) {
        error_setg(errp, "vme-testdev: irq-level must be 0 (none) to %d",
                   VME_LEVELS);
        return;
    }
    if (t->size < 4 || t->size % 4) {
        error_setg(errp, "vme-testdev: size must be a nonzero multiple of 4");
        return;
    }
    vme_slave_add_window(VME_SLAVE(dev), t->am_mask, t->base, t->size, errp);
    if (*errp) {
        return;
    }
    t->ram = g_malloc0(t->size);
}

static void vme_testdev_finalize(Object *obj)
{
    VMETestDev *t = VME_TESTDEV(obj);

    g_free(t->ram);
}

static void vme_testdev_init(Object *obj)
{
    VMETestDev *t = VME_TESTDEV(obj);

    object_property_add_uint64_ptr(obj, "accesses", &t->accesses,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "advances", &t->advances,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "last-advance-ns",
                                   (uint64_t *)&t->last_advance_ns,
                                   OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "last-advance-seq",
                                   &t->last_advance_seq, OBJ_PROP_FLAG_READ);
    object_property_add_uint64_ptr(obj, "last-reset-seq",
                                   &t->last_reset_seq, OBJ_PROP_FLAG_READ);
}

static const VMStateDescription vmstate_vme_testdev = {
    .name = TYPE_VME_TESTDEV,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VME_SLAVE(parent_obj, VMETestDev),
        VMSTATE_VBUFFER_UINT32(ram, VMETestDev, 1, NULL, size),
        VMSTATE_UINT64(accesses, VMETestDev),
        VMSTATE_END_OF_LIST()
    }
};

static const Property vme_testdev_properties[] = {
    DEFINE_PROP_UINT32("base", VMETestDev, base, 0),
    DEFINE_PROP_UINT32("size", VMETestDev, size, 0x1000),
    DEFINE_PROP_UINT64("am-mask", VMETestDev, am_mask, 1ULL << 0x3d),
    DEFINE_PROP_UINT64("delay-ns", VMETestDev, delay_ns, 0),
    DEFINE_PROP_UINT64("berr-addr", VMETestDev, berr_addr,
                       VME_TESTDEV_NO_BERR),
    DEFINE_PROP_UINT8("irq-level", VMETestDev, irq_level, 0),
    DEFINE_PROP_UINT8("vector", VMETestDev, vector, 0),
};

static void vme_testdev_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VMESlaveClass *k = VME_SLAVE_CLASS(klass);

    k->realize = vme_testdev_realize;
    k->access = vme_testdev_access;
    k->iack = vme_testdev_iack;
    k->advance = vme_testdev_advance;
    k->bus_reset = vme_testdev_bus_reset;
    dc->vmsd = &vmstate_vme_testdev;
    dc->desc = "VME test slave";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_props(dc, vme_testdev_properties);
}

static const TypeInfo vme_testdev_types[] = {
    {
        .name = TYPE_VME_TESTDEV,
        .parent = TYPE_VME_SLAVE,
        .instance_size = sizeof(VMETestDev),
        .instance_init = vme_testdev_init,
        .instance_finalize = vme_testdev_finalize,
        .class_init = vme_testdev_class_init,
    },
};

DEFINE_TYPES(vme_testdev_types)
