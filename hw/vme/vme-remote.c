/*
 * vme-remote: a VME slave modeled in another program
 *
 * The device answers one window of VME addresses as the client of the
 * vme-remote protocol, version 1.1, which docs/interop/vme-remote.rst
 * specifies and this file follows field for field.  It forwards every
 * cycle in its window, stamped with QEMU's virtual clock, to a server
 * over a socket character device, and takes the cycle's completion time,
 * result, data and the interrupt levels the server requests from the
 * reply.  It knows a window, a quantum and a connection, and nothing about
 * the slave behind them.
 *
 * Frames.  Every frame is a 16-byte header (magic "VMER", type, flags,
 * total length, sequence number; little-endian) followed by a payload
 * whose size the type fixes.  QEMU speaks first and the server only
 * answers: HELLO once, then ACCESS and YIELD frames, each answered by a
 * REPLY, except a 4-byte write posted within the credit the server
 * grants; DETACH when QEMU rejects a reply; BYE when QEMU exits.  So
 * interrupt levels change only at the completion of a reply, in reply
 * order.
 *
 * Time.  Every frame is stamped no earlier than the last completion and
 * no later than one quantum after the last reply, and below 2^62 ns, the
 * end of the VME bus's time range.  A yield goes out exactly one quantum
 * after the last reply: from the yield timer, or from advance(), which the
 * bus calls before every cycle and every bus reset, so a cycle that starts
 * later than the clock still meets every delivery point before it in time
 * order.  Under instruction counting the yield timer runs at the first
 * instruction boundary at or after its time, so QEMU's clock can stand
 * past a yield's time by less than one instruction before the yield goes
 * out; the yield still carries its due time, and so does a BYE sent from
 * there.
 *
 * One send function.  Every frame between HELLO and BYE goes out through
 * vme_remote_send(), and its reply is read and applied there, with the BQL
 * held throughout; the device never releases the BQL.  So a frame is
 * indivisible for the rest of QEMU, and the stream is ordered by
 * construction, whichever thread sends.  There is no host-time timeout: a
 * server that stops answering stops QEMU until it is killed.
 *
 * The exchange.  It is awaiting until a HELLO_REPLY accepts HELLO,
 * attached while it runs, and ended for the rest of the process once
 * anything ends it: a DISCONNECT, a reply QEMU rejects, the connection's
 * first close, a stamp outside the time rules, or a snapshot load.  A
 * device that is not attached answers its window from the disconnected
 * image, which is empty (every read 0) until a HELLO_REPLY hands one
 * over, requests no interrupt, and never stops QEMU.
 *
 * The connection.  The frontend registers an event handler and no read
 * handler, so QEMU's main loop never reads the socket; only the send
 * function reads and writes it, synchronously.  The handler ends the
 * exchange at the first CHR_EVENT_CLOSED and touches nothing but the
 * device's own state: the socket character device sends that event with
 * its write lock held, so a call back into the character device would
 * deadlock.  Ending at the first close means that a listening character
 * device carries no second exchange.
 *
 * Snapshots.  The exchange belongs to one connection and is not migrated.
 * The reset with which a snapshot load begins ends it, and a QEMU that
 * receives an incoming migration opens it only when the migrated VM first
 * starts, with HELLO's RESUME flag if the migrated device was paused.  So
 * no load but QMP's xen-load-devices-state reaches a live exchange, and a
 * cycle that starts before the last completion, which only such a load
 * can bring about, ends the exchange.
 *
 * Every byte from the server is untrusted: each field of each frame is
 * validated before it is acted on, and a frame that breaks a rule ends
 * the exchange.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/config-file.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/notify.h"
#include "qemu/option.h"
#include "qemu/timer.h"
#include "qemu-version.h"
#include "chardev/char-fe.h"
#include "exec/icount.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/vme/vme.h"
#include "migration/vmstate.h"
#include "system/qtest.h"
#include "system/runstate.h"
#include "system/system.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_VME_REMOTE "vme-remote"
OBJECT_DECLARE_SIMPLE_TYPE(VMERemote, VME_REMOTE)

/* The protocol, version 1.1 (docs/interop/vme-remote.rst). */
#define VMER_MAJOR              1
#define VMER_MINOR              1       /* the highest minor implemented */

#define VMER_HDR_LEN            16
#define VMER_HDR_MAGIC          0
#define VMER_HDR_TYPE           4
#define VMER_HDR_FLAGS          5
#define VMER_HDR_LENGTH         6
#define VMER_HDR_SEQ            8

#define VMER_HELLO              0x01
#define VMER_ACCESS             0x02
#define VMER_YIELD              0x03
#define VMER_DETACH             0x04
#define VMER_BYE                0x05
#define VMER_HELLO_REPLY        0x81
#define VMER_REPLY              0x82

#define VMER_HELLO_LEN          112
#define VMER_ACCESS_LEN         40
#define VMER_YIELD_LEN          24
#define VMER_DETACH_LEN         32
#define VMER_BYE_LEN            24
#define VMER_HELLO_REPLY_LEN    296
#define VMER_REPLY_LEN          40

#define VMER_POSTED             0x01    /* ACCESS writes, minor 1 */
#define VMER_PAUSE              0x02    /* REPLY to a PAUSABLE YIELD */
#define VMER_PAUSABLE           0x04    /* YIELD */
#define VMER_RESUME             0x08    /* HELLO */

/* ACCESS kinds */
#define VMER_READ               1
#define VMER_WRITE              2
#define VMER_IACK               3
#define VMER_RESET              4

/* REPLY status */
#define VMER_OK                 0
#define VMER_BERR               1
#define VMER_TIMEOUT            2
#define VMER_PASS               3
#define VMER_DISCONNECT         4

/* HELLO_REPLY status */
#define VMER_ACCEPTED           0
#define VMER_REFUSED_MAJOR      1
#define VMER_REFUSED_FIELD      2

/* DETACH reasons */
#define VMER_DETACH_FIELD       1
#define VMER_DETACH_SEQ         2
#define VMER_DETACH_COMPLETION  3
#define VMER_DETACH_PAUSE       4

/* HELLO payload offsets */
#define VMER_HELLO_FLAGS        VMER_HDR_FLAGS
#define VMER_HELLO_MAJOR        16
#define VMER_HELLO_MINOR        18
#define VMER_HELLO_INSTRUCTION_NS 20
#define VMER_HELLO_AM_MASK      24
#define VMER_HELLO_BASE         32
#define VMER_HELLO_SIZE         36
#define VMER_HELLO_BUS_TIMEOUT  40
#define VMER_HELLO_QUANTUM      48
#define VMER_HELLO_START        56
#define VMER_HELLO_VERSION      64
#define VMER_VERSION_LEN        48

/* HELLO_REPLY payload offsets */
#define VMER_HR_MAJOR           16
#define VMER_HR_MINOR           18
#define VMER_HR_STATUS          20
#define VMER_HR_FIELD           21
#define VMER_HR_IRQ             22
#define VMER_HR_NWINDOWS        23
#define VMER_HR_NIMAGE          24
#define VMER_HR_RSVD1           25      /* 3 bytes */
#define VMER_HR_CREDIT          28
#define VMER_HR_IMAGE_DEFAULT   32
#define VMER_HR_RSVD2           36      /* 4 bytes */
#define VMER_HR_WINDOWS         40      /* 8 x {base, size} */
#define VMER_HR_IMAGE           104     /* 16 x {mask, match, value} */

/* ACCESS, YIELD, DETACH, BYE and REPLY payload offsets */
#define VMER_STAMP              16      /* also DETACH's and BYE's time */
#define VMER_ACC_KIND           24
#define VMER_ACC_WIDTH          25
#define VMER_ACC_AM             26
#define VMER_ACC_LEVEL          27
#define VMER_ACC_ADDRESS        28
#define VMER_ACC_DATA           32
#define VMER_DETACH_REASON      24
#define VMER_REP_COMPLETION     16
#define VMER_REP_STATUS         24
#define VMER_REP_IRQ            25
#define VMER_REP_RSVD1          26      /* 2 bytes */
#define VMER_REP_DATA           28
#define VMER_REP_CREDIT         32
#define VMER_REP_RSVD2          36      /* 4 bytes */

#define VMER_MAX_WINDOWS        8
#define VMER_MAX_IMAGE          16
#define VMER_MAX_CREDIT         65535
#define VMER_MAX_INSTRUCTION_NS 1024    /* -icount shift=10 */
#define VMER_MAX_SHIFT          10
/*
 * Every stamp, HELLO's start_ns and BYE's final_ns lie below 2^62, the
 * end of the VME bus's time range, and the quantum and the bus timeout
 * are at most 2^60, so their sum stays below 2^63.
 */
#define VMER_TIME_LIMIT         VME_TIME_LIMIT
#define VMER_INTERVAL_MAX       (INT64_C(1) << 60)

/* Where the exchange stands (header comment). */
typedef enum VMERemoteState {
    VME_REMOTE_AWAITING,
    VME_REMOTE_ATTACHED,
    VME_REMOTE_ENDED,
} VMERemoteState;

/* One entry of the disconnected image. */
typedef struct VMERemoteImageEntry {
    uint32_t mask;
    uint32_t match;
    uint32_t value;
} VMERemoteImageEntry;

/* A range of VME addresses where 4-byte writes may be posted (minor 1). */
typedef struct VMERemoteWindow {
    uint32_t base;
    uint32_t size;
} VMERemoteWindow;

/* An ACCESS or YIELD to send. */
typedef struct VMERemoteRequest {
    uint8_t type;               /* VMER_ACCESS or VMER_YIELD */
    uint8_t flags;              /* VMER_POSTED or VMER_PAUSABLE */
    int64_t time;               /* a cycle's start, or the time it is due */
    uint8_t kind;               /* ACCESS: VMER_READ .. VMER_RESET */
    uint8_t width;
    uint8_t am;
    uint8_t level;
    uint32_t address;
    uint32_t data;
} VMERemoteRequest;

/* A validated REPLY, or what a posted write stands for. */
typedef struct VMERemoteReply {
    int64_t completion;
    uint8_t status;
    uint8_t irq;
    uint32_t data;
    uint32_t credit;
    bool pause;                 /* VMER_PAUSE: stop the guest at this yield */
} VMERemoteReply;

/* What became of a frame sent. */
typedef enum VMERemoteOutcome {
    VME_REMOTE_REPLIED,         /* a valid reply, or the write was posted */
    VME_REMOTE_DISCONNECTED,    /* a valid reply ending the exchange */
    VME_REMOTE_REJECTED,        /* an invalid reply: QEMU sends DETACH */
    VME_REMOTE_LOST,            /* end of file or a channel error */
} VMERemoteOutcome;

struct VMERemote {
    VMESlave parent_obj;

    /* properties */
    CharFrontend chr;
    uint32_t base;
    uint32_t size;
    uint64_t am_mask;
    uint64_t quantum_ns;
    bool hold_pause_stop;       /* x-hold-pause-stop, for a test only */

    /* The exchange, not migrated: it belongs to one connection. */
    VMERemoteState state;
    bool connected;             /* the connection has not closed yet */
    bool hello_sent;
    bool link_busy;             /* a frame is in flight */
    uint64_t next_seq;
    int64_t bus_timeout_ns;
    uint16_t minor;
    int64_t last_completion;    /* latest completion of any cycle sent */
    int64_t last_reply;         /* completion of the latest REPLY */
    /*
     * BYE's floor: the latest completion forwarded on the connection, a
     * posted write's and a DISCONNECT's included, and a DETACH's stamp.
     */
    int64_t bye_floor;
    uint32_t credit;            /* writes that may be posted */
    bool level_pending;         /* a level change waits for its time */
    uint8_t pending_levels;
    int64_t pending_at;
    bool pause_pending;         /* a PAUSE withholds the yields */
    bool pause_stop_due;        /* x-hold-pause-stop holds back pause_bh */
    VMERemoteWindow windows[VMER_MAX_WINDOWS];
    unsigned nwindows;
    VMERemoteImageEntry image[VMER_MAX_IMAGE];
    unsigned nimage;
    uint32_t image_default;
    QEMUTimer *yield_timer;
    QEMUTimer *level_timer;
    QEMUBH *pause_bh;
    Notifier exit_notifier;

    /*
     * The resume facts, migrated: whether a PAUSE is pending, and the last
     * reply, the paused delivery point's time.  Kept from a load only
     * while the exchange is awaiting, and forgotten by every reset.
     */
    bool resume_pause;
    int64_t resume_at;
};

static int64_t vme_remote_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static int64_t vme_remote_next_yield(VMERemote *s)
{
    return s->last_reply + (int64_t)s->quantum_ns;
}

static void vme_remote_put_header(uint8_t *f, uint8_t type, uint8_t flags,
                                  uint16_t len, uint64_t seq)
{
    memcpy(f + VMER_HDR_MAGIC, "VMER", 4);
    f[VMER_HDR_TYPE] = type;
    f[VMER_HDR_FLAGS] = flags;
    stw_le_p(f + VMER_HDR_LENGTH, len);
    stq_le_p(f + VMER_HDR_SEQ, seq);
}

/* True if every byte in f[from, to) is zero. */
static bool vme_remote_zero(const uint8_t *f, size_t from, size_t to)
{
    size_t i;

    for (i = from; i < to; i++) {
        if (f[i]) {
            return false;
        }
    }
    return true;
}

/* Write a whole frame; false on failure. */
static bool vme_remote_write(VMERemote *s, const uint8_t *f, int len)
{
    return qemu_chr_fe_write_all(&s->chr, f, len) == len;
}

/* Read a whole frame; 0, -EPIPE at end of file, or another -errno. */
static int vme_remote_read(VMERemote *s, uint8_t *f, int len)
{
    int n = qemu_chr_fe_read_all(&s->chr, f, len);

    if (n < 0) {
        return n;
    }
    return n == len ? 0 : -EPIPE;
}

/* Drive the bus lines to 'levels' now. */
static void vme_remote_drive(VMERemote *s, uint8_t levels)
{
    VMESlave *slave = VME_SLAVE(s);
    unsigned level;

    for (level = 1; level <= VME_LEVELS; level++) {
        bool on = levels & (1u << (level - 1));

        if (on != !!(slave->levels & (1u << (level - 1)))) {
            vme_slave_set_irq(slave, level, on);
        }
    }
}

/* Apply the pending level change if it is due by 't'. */
static void vme_remote_apply_due_levels(VMERemote *s, int64_t t)
{
    if (s->level_pending && s->pending_at <= t) {
        s->level_pending = false;
        timer_del(s->level_timer);
        vme_remote_drive(s, s->pending_levels);
    }
}

static void vme_remote_level_timer_cb(void *opaque)
{
    VMERemote *s = opaque;

    vme_remote_apply_due_levels(s, vme_remote_now());
}

/*
 * The one place the levels change while the exchange runs: to a reply's
 * levels at its completion time.  The slot is empty here, because the
 * change before it took effect at the last completion, and every frame is
 * stamped at or after the last completion and applies due changes before
 * it is written.
 */
static void vme_remote_set_levels(VMERemote *s, uint8_t levels, int64_t at)
{
    assert(!s->level_pending);
    if (at <= vme_remote_now()) {
        vme_remote_drive(s, levels);
        return;
    }
    s->level_pending = true;
    s->pending_levels = levels;
    s->pending_at = at;
    timer_mod(s->level_timer, at);
}

/*
 * End the exchange for the rest of the process.  It changes the device's
 * own state alone, and never calls into the character device, since the
 * close event handler calls it.  Ending again changes nothing.  An ended
 * exchange keeps no timed state: it requests no interrupt and has no
 * level change, yield or PAUSE to come.
 */
static void vme_remote_end(VMERemote *s, const char *why)
{
    if (s->state == VME_REMOTE_ENDED) {
        return;
    }
    error_report("vme-remote: the exchange ended: %s", why);
    trace_vme_remote_end(why);
    s->state = VME_REMOTE_ENDED;
    s->level_pending = false;
    timer_del(s->level_timer);
    timer_del(s->yield_timer);
    vme_remote_drive(s, 0);
    s->pause_pending = false;
}

/*
 * End the exchange and close the connection without a frame: after a
 * channel error, when the device runs out of time, at a load, or when an
 * incoming QEMU has no exchange to resume.  The server reads end of file.
 */
static void vme_remote_close(VMERemote *s, const char *why)
{
    vme_remote_end(s, why);
    if (s->connected) {
        s->connected = false;
        qemu_chr_fe_disconnect(&s->chr);
    }
}

/*
 * The connection closed, from the server's side or through a failed write
 * or read of the device's own.  The socket character device sends this
 * with its write lock held, so the handler only ends the exchange.
 */
static void vme_remote_chr_event(void *opaque, QEMUChrEvent event)
{
    VMERemote *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        s->connected = false;
        vme_remote_end(s, "the connection closed");
    }
}

/*
 * Reject a reply: end the exchange and tell the server with DETACH,
 * stamped 'stamp', the stamp of the frame whose reply it rejects.
 */
static void vme_remote_detach(VMERemote *s, int reason, int64_t stamp,
                              const char *why)
{
    uint8_t f[VMER_DETACH_LEN] = { 0 };

    trace_vme_remote_detach(reason, stamp);
    vme_remote_end(s, why);
    if (!s->connected) {
        return;
    }
    vme_remote_put_header(f, VMER_DETACH, 0, VMER_DETACH_LEN, s->next_seq++);
    stq_le_p(f + VMER_STAMP, stamp);
    f[VMER_DETACH_REASON] = reason;
    s->bye_floor = MAX(s->bye_floor, stamp);
    if (!vme_remote_write(s, f, sizeof(f))) {
        vme_remote_close(s, "channel error");
    }
}

/* The reply statuses the protocol allows for the frame 'req'. */
static bool vme_remote_status_allowed(const VMERemoteRequest *req,
                                      uint8_t status)
{
    if (req->type == VMER_YIELD) {
        return status == VMER_OK || status == VMER_DISCONNECT;
    }
    switch (req->kind) {
    case VMER_READ:
    case VMER_WRITE:
        return status == VMER_OK || status == VMER_BERR ||
               status == VMER_TIMEOUT || status == VMER_DISCONNECT;
    case VMER_IACK:
        return status == VMER_OK || status == VMER_PASS ||
               status == VMER_DISCONNECT;
    default:                    /* VMER_RESET */
        return status == VMER_OK || status == VMER_DISCONNECT;
    }
}

/*
 * Check the REPLY 'f' to 'req', numbered 'seq' and stamped 'stamp',
 * against every rule of the protocol, and decode it into *rep.  Returns
 * 0, or returns the DETACH reason and sets *why.  It changes nothing in
 * 's'.
 */
static int vme_remote_check_reply(const VMERemote *s, const uint8_t *f,
                                  const VMERemoteRequest *req, uint64_t seq,
                                  int64_t stamp, VMERemoteReply *rep,
                                  const char **why)
{
    bool is_access = req->type == VMER_ACCESS;
    uint8_t flags = f[VMER_HDR_FLAGS];
    uint64_t completion = ldq_le_p(f + VMER_REP_COMPLETION);
    uint64_t deadline = stamp + s->bus_timeout_ns;
    bool completes_at_stamp;

    rep->status = f[VMER_REP_STATUS];
    rep->irq = f[VMER_REP_IRQ];
    rep->data = ldl_le_p(f + VMER_REP_DATA);
    rep->credit = ldl_le_p(f + VMER_REP_CREDIT);
    rep->pause = flags & VMER_PAUSE;

    if (ldq_le_p(f + VMER_HDR_SEQ) != seq) {
        *why = "a reply with the wrong sequence number";
        return VMER_DETACH_SEQ;
    }
    if (flags & ~VMER_PAUSE) {
        *why = "a reply with an unknown flag";
        return VMER_DETACH_FIELD;
    }
    if (rep->pause &&
        !(req->type == VMER_YIELD && (req->flags & VMER_PAUSABLE))) {
        *why = "PAUSE on a reply to a frame other than a pausable yield";
        return VMER_DETACH_PAUSE;
    }
    if (!vme_remote_status_allowed(req, rep->status)) {
        *why = "a reply status the frame does not allow";
        return VMER_DETACH_FIELD;
    }
    if ((rep->irq & 0x80) || (rep->status == VMER_DISCONNECT && rep->irq)) {
        *why = "a reply with invalid interrupt levels";
        return VMER_DETACH_FIELD;
    }
    if (is_access && req->kind == VMER_READ && rep->status == VMER_OK) {
        if (req->width < 4 && rep->data >> (8 * req->width)) {
            *why = "read data wider than the access";
            return VMER_DETACH_FIELD;
        }
    } else if (is_access && req->kind == VMER_IACK &&
               rep->status == VMER_OK) {
        if (rep->data > 0xff) {
            *why = "a vector above 0xff";
            return VMER_DETACH_FIELD;
        }
    } else if (rep->data) {
        *why = "data in a reply that carries none";
        return VMER_DETACH_FIELD;
    }
    if (rep->credit > VMER_MAX_CREDIT ||
        ((s->minor == 0 || rep->status == VMER_DISCONNECT) && rep->credit)) {
        *why = "a credit the reply may not grant";
        return VMER_DETACH_FIELD;
    }
    if (!vme_remote_zero(f, VMER_REP_RSVD1, VMER_REP_RSVD1 + 2) ||
        !vme_remote_zero(f, VMER_REP_RSVD2, VMER_REPLY_LEN)) {
        *why = "nonzero reserved bytes in a reply";
        return VMER_DETACH_FIELD;
    }

    /*
     * The stamp lies below 2^62 and the bus timeout is at most 2^60, so
     * the deadline fits, and a completion within the range below fits
     * QEMU's signed clock.
     */
    completes_at_stamp = !is_access || req->kind == VMER_RESET ||
                         rep->status == VMER_DISCONNECT ||
                         (req->kind == VMER_IACK && rep->status == VMER_PASS);
    if (completion < (uint64_t)stamp || completion > deadline ||
        (completes_at_stamp && completion != (uint64_t)stamp) ||
        (rep->status == VMER_TIMEOUT && completion != deadline)) {
        *why = "a completion outside the stamp-to-deadline range";
        return VMER_DETACH_COMPLETION;
    }
    rep->completion = completion;
    return 0;
}

/* Stop the VM at the PAUSE, unless something ended the PAUSE first. */
static void vme_remote_pause_bh(void *opaque)
{
    VMERemote *s = opaque;

    if (s->pause_pending) {
        vm_stop(RUN_STATE_PAUSED);
    }
}

/*
 * Steps 4 and 5 of the send function: write the frame 'req', stamped
 * 'stamp' and numbered 'seq', and unless it is posted, read its reply and
 * check it into *rep.  Returns the outcome; for REJECTED it sets *reason,
 * and for every outcome but REPLIED, *why.
 */
static VMERemoteOutcome vme_remote_exchange(VMERemote *s,
                                            const VMERemoteRequest *req,
                                            int64_t stamp, uint64_t seq,
                                            VMERemoteReply *rep, int *reason,
                                            const char **why)
{
    uint8_t f[VMER_ACCESS_LEN] = { 0 };
    uint8_t r[VMER_REPLY_LEN];
    uint16_t len = req->type == VMER_YIELD ? VMER_YIELD_LEN : VMER_ACCESS_LEN;
    int err;

    vme_remote_put_header(f, req->type, req->flags, len, seq);
    stq_le_p(f + VMER_STAMP, stamp);
    if (req->type == VMER_ACCESS) {
        f[VMER_ACC_KIND] = req->kind;
        f[VMER_ACC_WIDTH] = req->width;
        f[VMER_ACC_AM] = req->am;
        f[VMER_ACC_LEVEL] = req->level;
        stl_le_p(f + VMER_ACC_ADDRESS, req->address);
        stl_le_p(f + VMER_ACC_DATA, req->data);
    }
    trace_vme_remote_send(req->type, req->flags, seq, stamp, req->kind,
                          req->address, req->data);
    if (!vme_remote_write(s, f, len)) {
        *why = "channel error";
        return VME_REMOTE_LOST;
    }
    if (req->flags & VMER_POSTED) {
        /* A posted write has no reply: it completes at its stamp. */
        *rep = (VMERemoteReply) { .completion = stamp, .status = VMER_OK };
        return VME_REMOTE_REPLIED;
    }

    err = vme_remote_read(s, r, VMER_HDR_LEN);
    if (err == 0 &&
        (memcmp(r + VMER_HDR_MAGIC, "VMER", 4) ||
         r[VMER_HDR_TYPE] != VMER_REPLY ||
         lduw_le_p(r + VMER_HDR_LENGTH) != VMER_REPLY_LEN)) {
        *reason = VMER_DETACH_FIELD;
        *why = "a reply with a bad header";
        return VME_REMOTE_REJECTED;
    }
    if (err == 0) {
        err = vme_remote_read(s, r + VMER_HDR_LEN,
                              VMER_REPLY_LEN - VMER_HDR_LEN);
    }
    if (err < 0) {
        *why = err == -EPIPE ? "end of file" : "channel error";
        return VME_REMOTE_LOST;
    }

    *reason = vme_remote_check_reply(s, r, req, seq, stamp, rep, why);
    if (*reason) {
        return VME_REMOTE_REJECTED;
    }
    trace_vme_remote_reply(seq, rep->status, rep->completion, rep->irq,
                           rep->data, rep->credit, r[VMER_HDR_FLAGS]);
    if (rep->status == VMER_DISCONNECT) {
        *why = "the server ended the exchange";
        return VME_REMOTE_DISCONNECTED;
    }
    return VME_REMOTE_REPLIED;
}

/* Step 6 for a valid reply to 'req', or a posted write: take its effects. */
static void vme_remote_apply_reply(VMERemote *s, const VMERemoteRequest *req,
                                   const VMERemoteReply *rep)
{
    s->last_completion = rep->completion;
    s->bye_floor = MAX(s->bye_floor, rep->completion);
    if (req->flags & VMER_POSTED) {
        /* Not a delivery point: the yield timer stays where it is. */
        s->credit--;
        return;
    }
    s->last_reply = rep->completion;
    s->credit = rep->credit;
    vme_remote_set_levels(s, rep->irq, rep->completion);
    timer_mod(s->yield_timer, vme_remote_next_yield(s));
    if (rep->pause) {
        /*
         * Stop the guest at this yield: pause the CPU now, on its own
         * thread, and stop the VM from the main loop.  A bottom half,
         * unlike a stop request, is not cancelled by a cont.
         */
        s->pause_pending = true;
        cpu_pause(first_cpu);
        if (s->hold_pause_stop) {
            s->pause_stop_due = true;
        } else {
            qemu_bh_schedule(s->pause_bh);
        }
    }
}

static void vme_remote_end_pause(VMERemote *s, int64_t when);

/*
 * The one send function.  Sends 'req' and, unless it is posted, reads and
 * validates its reply.  Returns true with *rep filled (for a posted write,
 * a completion at the stamp), or false if the exchange is not attached or
 * ends now; the caller then serves the cycle from the image.  Called with
 * the BQL held, which it never releases.
 */
static bool vme_remote_send(VMERemote *s, const VMERemoteRequest *req,
                            VMERemoteReply *rep)
{
    bool is_cycle = req->type == VMER_ACCESS && req->kind != VMER_RESET;
    VMERemoteOutcome outcome;
    const char *why = NULL;
    int reason = 0;
    int64_t stamp;
    uint64_t seq;

    /*
     * 1. Only an attached exchange sends.  A PAUSE withholds yields alone,
     * and any other frame ends it first, which sends the withheld yields.
     */
    if (s->state != VME_REMOTE_ATTACHED) {
        return false;
    }
    if (s->pause_pending) {
        assert(req->type != VMER_YIELD);
        vme_remote_end_pause(s, req->time);
        if (s->state != VME_REMOTE_ATTACHED) {
            return false;
        }
    }

    /*
     * 2. Stamp: a cycle with its start on the bus, a yield or a bus reset
     * with the later of its time and the last completion.  A cycle that
     * starts before the last completion, which only a load that turns the
     * clock back brings about, and a stamp past the time range end the
     * exchange without a frame.
     */
    if (is_cycle && req->time < s->last_completion) {
        vme_remote_close(s, "a cycle starts before the last completion");
        return false;
    }
    stamp = MAX(req->time, s->last_completion);
    if (stamp >= VMER_TIME_LIMIT) {
        vme_remote_close(s, "out of time: a stamp at or past 2^62 ns");
        return false;
    }
    assert(stamp <= vme_remote_next_yield(s));

    /* 3. Mark the link busy, apply the level change due by then, number. */
    s->link_busy = true;
    vme_remote_apply_due_levels(s, stamp);
    seq = s->next_seq++;

    /* 4 and 5.  Write the frame, read its reply and validate it. */
    outcome = vme_remote_exchange(s, req, stamp, seq, rep, &reason, &why);

    /* 6. Apply the outcome and mark the link free. */
    switch (outcome) {
    case VME_REMOTE_REPLIED:
        vme_remote_apply_reply(s, req, rep);
        break;
    case VME_REMOTE_DISCONNECTED:
        s->bye_floor = MAX(s->bye_floor, rep->completion);
        vme_remote_end(s, why);
        break;
    case VME_REMOTE_REJECTED:
        vme_remote_detach(s, reason, stamp, why);
        break;
    case VME_REMOTE_LOST:
        vme_remote_close(s, why);
        break;
    }
    s->link_busy = false;
    return outcome == VME_REMOTE_REPLIED;
}

/* Send every yield due at or before 'when', in order; a PAUSE holds them. */
static void vme_remote_send_due_yields(VMERemote *s, int64_t when,
                                       bool pausable)
{
    while (s->state == VME_REMOTE_ATTACHED && !s->pause_pending &&
           vme_remote_next_yield(s) <= when) {
        VMERemoteRequest req = {
            .type = VMER_YIELD,
            .flags = pausable ? VMER_PAUSABLE : 0,
            .time = vme_remote_next_yield(s),
        };
        VMERemoteReply rep;

        vme_remote_send(s, &req, &rep);
    }
}

/* Bring the exchange up to 'when': the yields due, then the levels. */
static void vme_remote_advance_to(VMERemote *s, int64_t when)
{
    vme_remote_send_due_yields(s, when, false);
    vme_remote_apply_due_levels(s, when);
}

/*
 * End a PAUSE before a frame stamped no earlier than 'when': send the
 * yields that fell due, each at its own time and without PAUSABLE, so
 * they go out before any later frame.
 */
static void vme_remote_end_pause(VMERemote *s, int64_t when)
{
    s->pause_pending = false;
    vme_remote_advance_to(s, MAX(when, vme_remote_now()));
}

/* The bus is about to run a cycle or a reset at 'when'. */
static void vme_remote_advance(VMESlave *slave, int64_t when)
{
    vme_remote_advance_to(VME_REMOTE(slave), when);
}

/*
 * The yield timer.  Under instruction counting it runs on the CPU's
 * thread between two guest instructions, under the qtest accelerator on
 * the main thread inside a clock step.  A yield sent on the CPU's own
 * thread while the CPU runs, neither stopped nor asked to stop, can stop
 * the guest without another instruction or frame: it is PAUSABLE.  Not
 * while the bridge holds the CPU, though: the hold's end would resume the
 * CPU that the PAUSE paused.
 */
static void vme_remote_yield_timer_cb(void *opaque)
{
    VMERemote *s = opaque;
    CPUState *cpu = first_cpu;
    bool pausable = qemu_cpu_is_self(cpu) && !cpu_is_stopped(cpu) &&
                    !cpu->stop &&
                    !vme_bus_master_held(vme_slave_bus(VME_SLAVE(s)));

    vme_remote_send_due_yields(s, vme_remote_now(), pausable);
}

/* What a disconnected slave reads at window offset 'offset'. */
static uint32_t vme_remote_image_read(VMERemote *s, uint32_t offset,
                                      unsigned width)
{
    uint32_t word_offset = offset & ~3u;
    uint32_t value = s->image_default;
    /*
     * The bus delivers accesses aligned to their width, as the memory core
     * refuses others; masking the lane to the width keeps every shift
     * below defined whatever the offset.
     */
    unsigned lane = offset & 3 & ~(width - 1);
    unsigned i;

    for (i = 0; i < s->nimage; i++) {
        if ((word_offset & s->image[i].mask) == s->image[i].match) {
            value = s->image[i].value;
            break;
        }
    }
    /* VME byte lanes: the lowest address travels on D31-D24. */
    switch (width) {
    case 1:
        return (value >> (24 - 8 * lane)) & 0xff;
    case 2:
        return (value >> (16 - 8 * lane)) & 0xffff;
    default:
        return value;
    }
}

/*
 * A write may be posted under minor 1, within the credit, if it is a
 * 4-byte write wholly inside a posting window.
 */
static bool vme_remote_postable(VMERemote *s, const VMEAccess *a)
{
    unsigned i;

    if (s->minor < 1 || s->credit == 0 || a->cycle != VME_CYCLE_WRITE ||
        a->size != 4) {
        return false;
    }
    for (i = 0; i < s->nwindows; i++) {
        if (a->addr >= s->windows[i].base &&
            (uint64_t)a->addr + a->size <=
            (uint64_t)s->windows[i].base + s->windows[i].size) {
            return true;
        }
    }
    return false;
}

static void vme_remote_access(VMESlave *slave, VMEAccess *a)
{
    VMERemote *s = VME_REMOTE(slave);
    VMERemoteRequest req = {
        .type = VMER_ACCESS,
        .kind = a->cycle == VME_CYCLE_READ ? VMER_READ : VMER_WRITE,
        .width = a->size,
        .am = a->am,
        .address = a->addr,
        .data = a->cycle == VME_CYCLE_WRITE ? a->data : 0,
        .time = a->start,
    };
    VMERemoteReply rep;

    if (vme_remote_postable(s, a)) {
        req.flags = VMER_POSTED;
    }
    if (!vme_remote_send(s, &req, &rep)) {
        /* The disconnected image: every cycle completes at its start. */
        a->completion = a->start;
        a->result = VME_OK;
        if (a->cycle == VME_CYCLE_READ) {
            a->data = vme_remote_image_read(s, a->addr - s->base, a->size);
        }
        return;
    }
    a->completion = rep.completion;
    switch (rep.status) {
    case VMER_OK:
        a->result = VME_OK;
        if (a->cycle == VME_CYCLE_READ) {
            a->data = rep.data;
        }
        break;
    case VMER_BERR:
        a->result = VME_BERR;
        break;
    default:
        a->result = VME_TIMEOUT;
        break;
    }
}

/* An interrupter passes an acknowledge at a level it does not request. */
static bool vme_remote_iack(VMESlave *slave, VMEAccess *a)
{
    VMERemote *s = VME_REMOTE(slave);
    VMERemoteRequest req = {
        .type = VMER_ACCESS,
        .kind = VMER_IACK,
        .width = 1,
        .level = a->level,
        .time = a->start,
    };
    VMERemoteReply rep;

    if (!(slave->levels & (1u << (a->level - 1)))) {
        return false;
    }
    if (!vme_remote_send(s, &req, &rep) || rep.status != VMER_OK) {
        return false;
    }
    a->data = rep.data;
    a->completion = rep.completion;
    a->result = VME_OK;
    return true;
}

/*
 * SYSRESET at 'when'.  The bus has called advance(when) just before, so
 * the RESET follows every yield due by then; during a PAUSE the send
 * function ends the PAUSE first.  A device that is not attached sends
 * nothing.
 */
static void vme_remote_bus_reset(VMESlave *slave, int64_t when)
{
    VMERemoteRequest req = {
        .type = VMER_ACCESS,
        .kind = VMER_RESET,
        .time = when,
    };
    VMERemoteReply rep;

    vme_remote_send(VME_REMOTE(slave), &req, &rep);
}

/* The name of the HELLO field at 'offset', or NULL. */
static const char *vme_remote_hello_field(uint8_t offset)
{
    switch (offset) {
    case VMER_HELLO_FLAGS:
        return "flags";
    case VMER_HELLO_INSTRUCTION_NS:
        return "instruction_ns";
    case VMER_HELLO_AM_MASK:
        return "am_mask";
    case VMER_HELLO_BASE:
        return "base";
    case VMER_HELLO_SIZE:
        return "size";
    case VMER_HELLO_BUS_TIMEOUT:
        return "bus_timeout_ns";
    case VMER_HELLO_QUANTUM:
        return "quantum_ns";
    case VMER_HELLO_START:
        return "start_ns";
    default:
        return NULL;
    }
}

/*
 * Check HELLO_REPLY 'f' against every rule of the protocol.  On
 * acceptance, store what it hands over and return true; otherwise set
 * *errp to the refusal or to the rule the reply breaks.
 */
static bool vme_remote_take_hello_reply(VMERemote *s, const uint8_t *f,
                                        Error **errp)
{
    uint8_t status = f[VMER_HR_STATUS];
    uint8_t field = f[VMER_HR_FIELD];
    uint16_t major = lduw_le_p(f + VMER_HR_MAJOR);
    uint16_t minor = lduw_le_p(f + VMER_HR_MINOR);
    uint8_t irq = f[VMER_HR_IRQ];
    uint8_t nwindows = f[VMER_HR_NWINDOWS];
    uint8_t nimage = f[VMER_HR_NIMAGE];
    uint32_t credit = ldl_le_p(f + VMER_HR_CREDIT);
    unsigned i;

    switch (status) {
    case VMER_ACCEPTED:
        if (field) {
            error_setg(errp, "invalid HELLO_REPLY: a field with "
                       "status 0");
            return false;
        }
        break;
    case VMER_REFUSED_MAJOR:
    case VMER_REFUSED_FIELD:
        if (status == VMER_REFUSED_MAJOR ? field != 0
                                         : !vme_remote_hello_field(field)) {
            error_setg(errp, "invalid HELLO_REPLY: field %u "
                       "with status %u", field, status);
            return false;
        }
        if (status == VMER_REFUSED_FIELD && major != VMER_MAJOR) {
            error_setg(errp, "invalid HELLO_REPLY: major version %u with "
                       "status %u", major, status);
            return false;
        }
        /*
         * Every major keeps HELLO_REPLY's fields up to field.  What follows
         * is zero in a refusal of major 1; a server of another major,
         * which only status 1 allows, lays it out by that major's rules,
         * so it is not read.
         */
        if (major == VMER_MAJOR &&
            !vme_remote_zero(f, VMER_HR_FIELD + 1, VMER_HELLO_REPLY_LEN)) {
            error_setg(errp, "invalid HELLO_REPLY: a nonzero "
                       "byte after the field of a refusal");
            return false;
        }
        if (status == VMER_REFUSED_MAJOR) {
            /* The server's own version: its major and highest minor. */
            error_setg(errp, "the server refused: it does not "
                       "speak major version %d (it speaks %u.%u)",
                       VMER_MAJOR, major, minor);
        } else {
            error_setg(errp, "the server refused: it does not "
                       "accept HELLO's %s (offset %u)",
                       vme_remote_hello_field(field), field);
        }
        return false;
    default:
        error_setg(errp, "invalid HELLO_REPLY: status %u is "
                   "unknown", status);
        return false;
    }

    if (major != VMER_MAJOR || minor > VMER_MINOR) {
        error_setg(errp, "invalid HELLO_REPLY: version %u.%u "
                   "accepted for HELLO's %d.%d", major, minor, VMER_MAJOR,
                   VMER_MINOR);
        return false;
    }
    if (irq & 0x80) {
        error_setg(errp, "invalid HELLO_REPLY: levels with "
                   "bit 7");
        return false;
    }
    if (nwindows > VMER_MAX_WINDOWS || nimage > VMER_MAX_IMAGE) {
        error_setg(errp, "invalid HELLO_REPLY: %u posting "
                   "windows and %u image entries", nwindows, nimage);
        return false;
    }
    if (credit > VMER_MAX_CREDIT) {
        error_setg(errp, "invalid HELLO_REPLY: a credit above "
                   "%d", VMER_MAX_CREDIT);
        return false;
    }
    if (minor == 0 && (nwindows || credit)) {
        error_setg(errp, "invalid HELLO_REPLY: posting under "
                   "minor 0");
        return false;
    }
    if (!vme_remote_zero(f, VMER_HR_RSVD1, VMER_HR_RSVD1 + 3) ||
        !vme_remote_zero(f, VMER_HR_RSVD2, VMER_HR_RSVD2 + 4)) {
        error_setg(errp, "invalid HELLO_REPLY: nonzero "
                   "reserved bytes");
        return false;
    }
    for (i = 0; i < VMER_MAX_WINDOWS; i++) {
        const uint8_t *e = f + VMER_HR_WINDOWS + 8 * i;
        uint32_t base = ldl_le_p(e), size = ldl_le_p(e + 4);

        if (i >= nwindows) {
            if (base || size) {
                error_setg(errp, "invalid HELLO_REPLY: an unused "
                           "posting window is not zero");
                return false;
            }
        } else if (size == 0 || base < s->base ||
                   (uint64_t)base + size > (uint64_t)s->base + s->size) {
            error_setg(errp, "invalid HELLO_REPLY: posting window "
                       "%u is empty or lies outside the device's window", i);
            return false;
        }
    }
    for (i = nimage; i < VMER_MAX_IMAGE; i++) {
        if (!vme_remote_zero(f, VMER_HR_IMAGE + 12 * i,
                             VMER_HR_IMAGE + 12 * (i + 1))) {
            error_setg(errp, "invalid HELLO_REPLY: an unused "
                       "image entry is not zero");
            return false;
        }
    }

    /* Valid: take it. */
    s->minor = minor;
    s->credit = credit;
    s->nwindows = nwindows;
    for (i = 0; i < nwindows; i++) {
        s->windows[i].base = ldl_le_p(f + VMER_HR_WINDOWS + 8 * i);
        s->windows[i].size = ldl_le_p(f + VMER_HR_WINDOWS + 8 * i + 4);
    }
    s->nimage = nimage;
    for (i = 0; i < nimage; i++) {
        const uint8_t *e = f + VMER_HR_IMAGE + 12 * i;

        s->image[i].mask = ldl_le_p(e);
        s->image[i].match = ldl_le_p(e + 4);
        s->image[i].value = ldl_le_p(e + 8);
    }
    s->image_default = ldl_le_p(f + VMER_HR_IMAGE_DEFAULT);
    vme_remote_drive(s, irq);
    return true;
}

/*
 * HELLO's version string: "QEMU", a space and QEMU's full version, cut at
 * 48 bytes, each byte outside printable ASCII written as '?'.
 */
static void vme_remote_put_version(uint8_t *field)
{
    static const char version[] = "QEMU " QEMU_FULL_VERSION;
    size_t i;

    for (i = 0; i < VMER_VERSION_LEN && version[i]; i++) {
        uint8_t c = version[i];

        field[i] = c >= 0x20 && c <= 0x7e ? c : '?';
    }
}

/*
 * The time one guest instruction advances the clock, as HELLO announces
 * it: 2^N ns under -icount shift=N, 0 under the qtest accelerator, which
 * counts no instructions.
 */
static int64_t vme_remote_instruction_ns(void)
{
    return qtest_enabled() ? 0 : icount_to_ns(1);
}

/*
 * Open the exchange: send HELLO, with 'flags' and 'start_ns', and check
 * HELLO_REPLY.  On acceptance the exchange is attached from 'start_ns',
 * which becomes its last completion and last reply.
 */
static bool vme_remote_hello(VMERemote *s, uint8_t flags, int64_t start_ns,
                             Error **errp)
{
    uint8_t f[VMER_HELLO_REPLY_LEN] = { 0 };
    int64_t instruction_ns = vme_remote_instruction_ns();
    int err;

    if (instruction_ns > VMER_MAX_INSTRUCTION_NS) {
        error_setg(errp, "the instruction time, %" PRId64
                   " ns, is above the protocol's limit of %d ns",
                   instruction_ns, VMER_MAX_INSTRUCTION_NS);
        return false;
    }
    if (start_ns < 0 || start_ns >= VMER_TIME_LIMIT) {
        error_setg(errp, "out of time: HELLO's start at %" PRId64
                   " ns", start_ns);
        return false;
    }

    vme_remote_put_header(f, VMER_HELLO, flags, VMER_HELLO_LEN,
                          s->next_seq++);
    stw_le_p(f + VMER_HELLO_MAJOR, VMER_MAJOR);
    stw_le_p(f + VMER_HELLO_MINOR, VMER_MINOR);
    stl_le_p(f + VMER_HELLO_INSTRUCTION_NS, instruction_ns);
    stq_le_p(f + VMER_HELLO_AM_MASK, s->am_mask);
    stl_le_p(f + VMER_HELLO_BASE, s->base);
    stl_le_p(f + VMER_HELLO_SIZE, s->size);
    stq_le_p(f + VMER_HELLO_BUS_TIMEOUT, s->bus_timeout_ns);
    stq_le_p(f + VMER_HELLO_QUANTUM, s->quantum_ns);
    stq_le_p(f + VMER_HELLO_START, start_ns);
    vme_remote_put_version(f + VMER_HELLO_VERSION);
    trace_vme_remote_send(VMER_HELLO, flags, 1, start_ns, 0, 0, 0);

    s->hello_sent = true;
    if (!vme_remote_write(s, f, VMER_HELLO_LEN)) {
        error_setg(errp, "HELLO not sent: channel error");
        return false;
    }
    memset(f, 0, sizeof(f));
    err = vme_remote_read(s, f, VMER_HDR_LEN);
    if (err == 0 &&
        (memcmp(f + VMER_HDR_MAGIC, "VMER", 4) ||
         f[VMER_HDR_TYPE] != VMER_HELLO_REPLY || f[VMER_HDR_FLAGS] ||
         lduw_le_p(f + VMER_HDR_LENGTH) != VMER_HELLO_REPLY_LEN ||
         ldq_le_p(f + VMER_HDR_SEQ) != 1)) {
        error_setg(errp, "invalid HELLO_REPLY: a bad header");
        return false;
    }
    if (err == 0) {
        err = vme_remote_read(s, f + VMER_HDR_LEN,
                              VMER_HELLO_REPLY_LEN - VMER_HDR_LEN);
    }
    if (err < 0) {
        error_setg(errp, "no HELLO_REPLY: %s",
                   err == -EPIPE ? "end of file" : "channel error");
        return false;
    }
    if (!vme_remote_take_hello_reply(s, f, errp)) {
        return false;
    }

    s->state = VME_REMOTE_ATTACHED;
    s->last_completion = start_ns;
    s->last_reply = start_ns;
    s->bye_floor = start_ns;
    timer_mod(s->yield_timer, vme_remote_next_yield(s));
    return true;
}

/*
 * The first start of an incoming QEMU's VM: resume the exchange from the
 * migrated PAUSE, with HELLO's RESUME flag and the paused delivery point's
 * time; without a PAUSE to resume from, close the connection.
 */
static void vme_remote_resume(VMERemote *s)
{
    Error *err = NULL;

    if (!s->resume_pause) {
        vme_remote_close(s, "the loaded state holds no PAUSE to resume from");
        return;
    }
    if (!vme_remote_hello(s, VMER_RESUME, s->resume_at, &err)) {
        vme_remote_close(s, error_get_pretty(err));
        error_free(err);
        return;
    }
    s->pause_pending = true;
}

/*
 * The VM starts.  QEMU runs this before it resumes any CPU.  An awaiting
 * exchange opens or ends, a pending PAUSE ends, and a device that is not
 * attached drives no level, since a load may have restored levels that no
 * server can change.
 */
static void vme_remote_vm_state_change(void *opaque, bool running,
                                       RunState state)
{
    VMERemote *s = opaque;

    if (!running) {
        return;
    }
    if (s->state == VME_REMOTE_AWAITING) {
        vme_remote_resume(s);
    }
    if (s->state == VME_REMOTE_ATTACHED && s->pause_pending) {
        vme_remote_end_pause(s, vme_remote_now());
    }
    if (s->state != VME_REMOTE_ATTACHED) {
        vme_remote_drive(s, 0);
    }
}

/*
 * QEMU exits.  Send BYE with the clock if that needs no wait, then mark
 * the exchange ended so that nothing is sent after it.  BYE goes out
 * when HELLO has gone out and the connection is still open, no frame is
 * in flight (QEMU may exit inside a frame's call chain, and BYE must not
 * come between the frame and its reply), and this thread may read the
 * virtual clock.  A pending PAUSE does not stop it.
 *
 * BYE carries the clock, capped while the exchange runs at the next
 * yield's time, then raised to the floor.  The cap is needed because QEMU
 * may stop the CPU after the instruction that crosses the next yield's
 * time and before the yield timer runs, leaving the clock past that time
 * by less than one instruction.  A result at or past 2^62 ns is out of
 * time, and no BYE goes out.  BYE is one write that does not wait: one
 * that would block or fails drops it, and a partial one leaves a
 * truncated frame, which the server finds followed by end of file.
 */
static void vme_remote_exit_notify(Notifier *n, void *data)
{
    VMERemote *s = container_of(n, VMERemote, exit_notifier);
    CPUState *cpu = current_cpu;
    bool attached = s->state == VME_REMOTE_ATTACHED;
    uint8_t f[VMER_BYE_LEN] = { 0 };
    int64_t final_ns;
    int sent;

    s->state = VME_REMOTE_ENDED;
    if (!s->hello_sent || !s->connected || s->link_busy ||
        (cpu && cpu->running && !cpu->neg.can_do_io)) {
        return;
    }
    final_ns = vme_remote_now();
    if (attached && final_ns > vme_remote_next_yield(s)) {
        trace_vme_remote_bye_capped(final_ns, vme_remote_next_yield(s));
        final_ns = vme_remote_next_yield(s);
    }
    final_ns = MAX(final_ns, s->bye_floor);
    if (final_ns >= VMER_TIME_LIMIT) {
        trace_vme_remote_bye_dropped(0);
        return;
    }
    vme_remote_put_header(f, VMER_BYE, 0, VMER_BYE_LEN, s->next_seq++);
    stq_le_p(f + VMER_STAMP, final_ns);
    sent = qemu_chr_fe_write(&s->chr, f, sizeof(f));
    if (sent != sizeof(f)) {
        trace_vme_remote_bye_dropped(MAX(sent, 0));
    }
}

/*
 * Whether -icount lets the virtual clock follow host time while the CPU
 * idles (sleep=on, the default): frame stamps would then depend on host
 * timing.
 */
static bool vme_remote_icount_sleeps(void)
{
    QemuOpts *opts = qemu_opts_find(qemu_find_opts("icount"), NULL);

    return !opts || qemu_opt_get_bool(opts, "sleep", true);
}

/*
 * The device needs a deterministic virtual clock: the qtest accelerator,
 * whose clock moves only when a test steps it, or TCG counting
 * instructions at a fixed rate (-icount shift=N, not shift=auto, whose
 * rate QEMU changes as it runs, and which QEMU itself lets through with
 * sleep=off) with sleep=off, so that an idle CPU's clock jumps to its
 * next timer instead of following host time.
 */
static bool vme_remote_check_clock(Error **errp)
{
    if (qtest_enabled()) {
        return true;
    }
    switch (icount_enabled()) {
    case ICOUNT_DISABLED:
        error_setg(errp, "vme-remote: needs instruction counting "
                   "(-icount shift=N,sleep=off, N from 0 to %d) or the "
                   "qtest accelerator", VMER_MAX_SHIFT);
        return false;
    case ICOUNT_ADAPTATIVE:
        error_setg(errp, "vme-remote: needs a fixed instruction time, but "
                   "-icount shift=auto adapts it (use shift=N, N from 0 "
                   "to %d)", VMER_MAX_SHIFT);
        return false;
    case ICOUNT_PRECISE:
        break;
    }
    if (vme_remote_icount_sleeps()) {
        error_setg(errp, "vme-remote: needs -icount sleep=off: with "
                   "sleep=on the clock follows host time while the CPU "
                   "idles");
        return false;
    }
    return true;
}

static void vme_remote_realize(DeviceState *dev, Error **errp)
{
    VMERemote *s = VME_REMOTE(dev);
    MachineState *ms = MACHINE(qdev_get_machine());
    Chardev *chr = qemu_chr_fe_get_driver(&s->chr);

    ERRP_GUARD();
    if (ms->smp.cpus != 1 || ms->smp.max_cpus != 1) {
        error_setg(errp, "vme-remote: the machine must have exactly one CPU");
        return;
    }
    if (!vme_remote_check_clock(errp)) {
        return;
    }
    /*
     * Only a socket character device reads synchronously, and HELLO goes
     * out before the main loop runs, so the connection must exist now.
     */
    if (!chr || !object_dynamic_cast(OBJECT(chr), TYPE_CHARDEV_SOCKET)) {
        error_setg(errp, "vme-remote: chardev must name a socket character "
                   "device");
        return;
    }
    if (!qemu_chr_fe_backend_open(&s->chr)) {
        error_setg(errp, "vme-remote: the socket character device '%s' is "
                   "not connected", chr->label);
        return;
    }
    if (s->base % 4) {
        error_setg(errp, "vme-remote: base must be a multiple of 4");
        return;
    }
    if (s->quantum_ns == 0 || s->quantum_ns > VMER_INTERVAL_MAX) {
        error_setg(errp, "vme-remote: quantum-ns must be from 1 to %" PRId64,
                   VMER_INTERVAL_MAX);
        return;
    }
    vme_slave_add_window(VME_SLAVE(dev), s->am_mask, s->base, s->size, errp);
    if (*errp) {
        return;
    }

    s->bus_timeout_ns = vme_bus_timeout_ns(vme_slave_bus(VME_SLAVE(dev)));
    s->next_seq = 1;
    s->connected = true;
    qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, vme_remote_chr_event,
                             NULL, s, NULL, true);
    s->yield_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                  vme_remote_yield_timer_cb, s);
    s->level_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                  vme_remote_level_timer_cb, s);

    /*
     * An incoming QEMU opens the exchange when the migrated VM first
     * starts; any other sends HELLO now.
     */
    if (!runstate_check(RUN_STATE_INMIGRATE) &&
        !vme_remote_hello(s, 0, vme_remote_now(), errp)) {
        error_prepend(errp, "vme-remote: ");
        timer_free(s->yield_timer);
        timer_free(s->level_timer);
        return;
    }

    /*
     * BYE goes out from the exit notifier, after QEMU's cleanup has
     * removed every character device: this reference, never dropped,
     * keeps the connection open until then.  A VME slave is never
     * unplugged.
     */
    object_ref(OBJECT(chr));
    s->pause_bh = qemu_bh_new(vme_remote_pause_bh, s);
    qemu_add_vm_change_state_handler(vme_remote_vm_state_change, s);
    s->exit_notifier.notify = vme_remote_exit_notify;
    qemu_add_exit_notifier(&s->exit_notifier);
}

/*
 * A reset forgets the resume facts, so they describe the loaded state only
 * while no reset has followed the load.  A snapshot load begins with a
 * reset of this type, and the exchange does not outlive the state it
 * belongs to: it ends here, before the VME interface resets the bus in
 * its exit phase.
 */
static void vme_remote_reset_hold(Object *obj, ResetType type)
{
    VMERemote *s = VME_REMOTE(obj);

    s->resume_pause = false;
    if (type == RESET_TYPE_SNAPSHOT_LOAD) {
        vme_remote_close(s, "a snapshot load replaces the state the exchange "
                         "belongs to");
    }
}

/*
 * Assert the levels of the latest reply once more.  Every device's exit
 * phase runs after every device's hold phase, so the levels reach the
 * interrupt controller after its own reset, whatever order the devices
 * reset in.
 */
static void vme_remote_reset_exit(Object *obj, ResetType type)
{
    VMESlave *slave = VME_SLAVE(obj);
    unsigned level;

    for (level = 1; level <= VME_LEVELS; level++) {
        if (slave->levels & (1u << (level - 1))) {
            vme_slave_set_irq(slave, level, true);
        }
    }
}

/* QEMU saves state with the BQL held, so a frame is never in flight. */
static bool vme_remote_pre_save(void *opaque, Error **errp)
{
    VMERemote *s = opaque;

    if (s->link_busy) {
        error_setg(errp, "vme-remote: a frame is in flight");
        return false;
    }
    return true;
}

/* The resume facts, in one temporary copy. */
typedef struct VMERemoteResumeFacts {
    VMERemote *parent;
    bool pause_pending;
    int64_t last_reply;
} VMERemoteResumeFacts;

static int vme_remote_facts_pre_save(void *opaque)
{
    VMERemoteResumeFacts *t = opaque;
    VMERemote *s = t->parent;

    t->pause_pending = s->state == VME_REMOTE_ATTACHED && s->pause_pending;
    t->last_reply = s->last_reply;
    return 0;
}

/* A load changes no exchange: an awaiting one keeps the facts to resume. */
static int vme_remote_facts_post_load(void *opaque, int version_id)
{
    VMERemoteResumeFacts *t = opaque;
    VMERemote *s = t->parent;

    if (s->state == VME_REMOTE_AWAITING) {
        s->resume_pause = t->pause_pending;
        s->resume_at = t->last_reply;
    }
    return 0;
}

static const VMStateDescription vmstate_vme_remote_facts = {
    .name = "vme-remote/resume",
    .pre_save = vme_remote_facts_pre_save,
    .post_load = vme_remote_facts_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(pause_pending, VMERemoteResumeFacts),
        VMSTATE_INT64(last_reply, VMERemoteResumeFacts),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_vme_remote = {
    .name = TYPE_VME_REMOTE,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save_errp = vme_remote_pre_save,
    .fields = (const VMStateField[]) {
        VMSTATE_VME_SLAVE(parent_obj, VMERemote),
        VMSTATE_WITH_TMP(VMERemote, VMERemoteResumeFacts,
                         vmstate_vme_remote_facts),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * x-hold-pause-stop, for a test of the PAUSE's stop against a stop of the
 * caller's own: while it is on, a PAUSE records that its stop is due
 * instead of scheduling it, and setting it off schedules a stop that is
 * due.
 */
static bool vme_remote_get_hold_pause_stop(Object *obj, Error **errp)
{
    return VME_REMOTE(obj)->hold_pause_stop;
}

static void vme_remote_set_hold_pause_stop(Object *obj, bool value,
                                           Error **errp)
{
    VMERemote *s = VME_REMOTE(obj);

    s->hold_pause_stop = value;
    if (!value && s->pause_stop_due) {
        s->pause_stop_due = false;
        qemu_bh_schedule(s->pause_bh);
    }
}

static void vme_remote_init(Object *obj)
{
    object_property_add_bool(obj, "x-hold-pause-stop",
                             vme_remote_get_hold_pause_stop,
                             vme_remote_set_hold_pause_stop);
}

static const Property vme_remote_properties[] = {
    DEFINE_PROP_CHR("chardev", VMERemote, chr),
    DEFINE_PROP_UINT32("base", VMERemote, base, 0),
    DEFINE_PROP_UINT32("size", VMERemote, size, 0),
    DEFINE_PROP_UINT64("am-mask", VMERemote, am_mask, 0),
    DEFINE_PROP_UINT64("quantum-ns", VMERemote, quantum_ns, 0),
};

static void vme_remote_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    VMESlaveClass *k = VME_SLAVE_CLASS(klass);

    k->realize = vme_remote_realize;
    k->advance = vme_remote_advance;
    k->access = vme_remote_access;
    k->iack = vme_remote_iack;
    k->bus_reset = vme_remote_bus_reset;
    rc->phases.hold = vme_remote_reset_hold;
    rc->phases.exit = vme_remote_reset_exit;
    dc->vmsd = &vmstate_vme_remote;
    dc->desc = "VME slave modeled in another program (vme-remote protocol)";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_props(dc, vme_remote_properties);
}

static const TypeInfo vme_remote_types[] = {
    {
        .name = TYPE_VME_REMOTE,
        .parent = TYPE_VME_SLAVE,
        .instance_size = sizeof(VMERemote),
        .instance_init = vme_remote_init,
        .class_init = vme_remote_class_init,
    },
};

DEFINE_TYPES(vme_remote_types)
