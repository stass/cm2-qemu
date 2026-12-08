/*
 * QTest testcase for the VME bus and the SPARCserver 600MP's VME interface
 *
 * The SS-600MP machine with vme-testdev slaves on its bus "vme.0".  Under
 * the qtest accelerator every access but a debugger's stands for the
 * CPU's, so qtest's own reads and writes make bus cycles, and nothing is
 * held.  The tests cover the interface's address decode and data widths,
 * the bus's window checks, timeouts, time limit, advance and reset calls,
 * interrupt acknowledge daisy chain and wired-OR lines, and the
 * asynchronous fault registers; and the path of a VME interrupt request
 * through the system interrupt controller to the CPU, which other sun4m
 * machines, without a VMEbus interface, do not have.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/wait.h>
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define VME_CONTROL         0xfdf010000ULL
#define VME_VFAR            0xfdf010004ULL
#define VME_VFSR            0xfdf010008ULL
#define VME_IACK            0xfd0000000ULL
#define VME_SPACE(n)        ((uint64_t)(0xa + (n)) << 32) /* 0 user D16 .. 3 */
#define SUPER_D16           2
#define SUPER_D32           3

#define CTL_R               (1u << 28)
#define VFSR_SIZ_BYTE       (1u << 29)
#define VFSR_TO             (1u << 28)
#define VFSR_BERR           (1u << 27)
#define VFSR_ERR            (1u << 25)
#define VFSR_S              (1u << 24)
#define VFSR_ME             (1u << 23)

#define TIMEOUT_NS          204800      /* the bus timer's period */
#define TIME_LIMIT_NS       (INT64_C(1) << 62)  /* the end of its time range */
#define ASYNC_IRQ           7           /* sun4m-vme's level-15 source */
#define VME_PATH            "/machine/vme"
#define VME_LEVELS          7           /* interrupt request levels 1-7 */

/*
 * The system interrupt registers, at their offsets from the controller's
 * base, PA 0xF_F141_0000 on the SS-600MP [Sun-4M System Architecture,
 * 950-1373-01 rev. 50, 5.7.3]: pending (SIPR), and the target mask (ITMR)
 * with its clear and set addresses.  Bits 6:0 are VME levels 7:1, and
 * bit 31 masks every source.
 */
#define INTCTLM_600MP       0xff1410000ULL
#define SIPR                0x0
#define ITMR                0x4
#define ITMR_CLEAR          0x8
#define ITMR_SET            0xc
#define SINTR_VME(level)    (1u << ((level) - 1))
#define SINTR_VME_ALL       0x7fu
#define SINTR_MA            (1u << 31)

/* The limit registers of the counter-timers, at PA 0xF_F130_0000. */
#define SYSTEM_TIMER_LIMIT  0xff1310000ULL
#define CPU0_TIMER_LIMIT    0xff1300000ULL

static const char machine[] = "-machine SS-600MP";

static uint64_t qom_get_uint(QTestState *qts, const char *id, const char *prop)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                           "{ 'path': %s, 'property': %s } }", path, prop);
    uint64_t v;

    g_assert(qdict_haskey(rsp, "return"));
    v = qdict_get_uint(rsp, "return");
    qobject_unref(rsp);
    return v;
}

static uint64_t accesses(QTestState *qts, const char *id)
{
    return qom_get_uint(qts, id, "accesses");
}

/*
 * One row of the decode: a physical address, the slave that must answer
 * it, and whether the space is 32 bits wide.
 */
typedef struct DecodeCase {
    uint64_t pa;
    const char *slave;
    bool d32;
} DecodeCase;

/*
 * Every row of the decode table, in each of the four spaces: PA<31:0>
 * selects A16 (0xFFFFxxxx), A24 (0xFFxxxxxx) or A32, the space selects
 * user or supervisor modifiers and the data width.  Each test slave
 * answers one modifier; the addresses include both sides of the A16/A24
 * and A24/A32 boundaries.
 */
static void test_decode(void)
{
    static const char *const names[4][3] = {
        { "a16u", "a24u", "a32u" }, { "a16u", "a24u", "a32u" },
        { "a16s", "a24s", "a32s" }, { "a16s", "a24s", "a32s" },
    };
    static const char *const all[] = {
        "a16u", "a16s", "a24u", "a24s", "a32u", "a32s",
    };
    static const uint32_t lows[3][2] = {
        { 0xffff0000, 0xfffffffc },     /* A16 0x0000 and 0xfffc */
        { 0xff000000, 0xfffefffc },     /* A24 0x000000 and 0xfefffc */
        { 0xfeff0000, 0xfefffffc },     /* A32, below the A24 range */
    };
    QTestState *qts = qtest_initf(
        "%s"
        " -device vme-testdev,id=a16u,bus=vme.0,slot=2,am-mask=0x%llx,"
        "base=0,size=0x10000"
        " -device vme-testdev,id=a16s,bus=vme.0,slot=3,am-mask=0x%llx,"
        "base=0,size=0x10000"
        " -device vme-testdev,id=a24u,bus=vme.0,slot=4,am-mask=0x%llx,"
        "base=0,size=0x1000000"
        " -device vme-testdev,id=a24s,bus=vme.0,slot=5,am-mask=0x%llx,"
        "base=0,size=0x1000000"
        " -device vme-testdev,id=a32u,bus=vme.0,slot=6,am-mask=0x%llx,"
        "base=0xfeff0000,size=0x10000"
        " -device vme-testdev,id=a32s,bus=vme.0,slot=7,am-mask=0x%llx,"
        "base=0xfeff0000,size=0x10000",
        machine, 1ULL << 0x29, 1ULL << 0x2d, 1ULL << 0x39, 1ULL << 0x3d,
        1ULL << 0x09, 1ULL << 0x0d);
    uint32_t value = 0x1000;
    int space, width, i, k;

    for (space = 0; space < 4; space++) {
        bool d32 = space & 1;

        for (width = 0; width < 3; width++) {
            for (i = 0; i < 2; i++) {
                DecodeCase c = {
                    .pa = VME_SPACE(space) | lows[width][i],
                    .slave = names[space][width],
                    .d32 = d32,
                };
                uint64_t before[ARRAY_SIZE(all)];

                for (k = 0; k < ARRAY_SIZE(all); k++) {
                    before[k] = accesses(qts, all[k]);
                }
                value += 0x1111;
                if (c.d32) {
                    qtest_writel(qts, c.pa, value | 0xab000000);
                    g_assert_cmphex(qtest_readl(qts, c.pa), ==,
                                    value | 0xab000000);
                } else {
                    qtest_writew(qts, c.pa, value & 0xffff);
                    g_assert_cmphex(qtest_readw(qts, c.pa), ==,
                                    value & 0xffff);
                }
                for (k = 0; k < ARRAY_SIZE(all); k++) {
                    bool answers = !strcmp(all[k], c.slave);

                    g_assert_cmpuint(accesses(qts, all[k]) - before[k], ==,
                                     answers ? 2 : 0);
                }
            }
        }
    }

    /*
     * The 16- and 32-bit spaces reach the same slaves; the byte at the
     * lowest address travels on D31-D24.
     */
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff000100, 0x11223344);
    g_assert_cmphex(qtest_readw(qts, VME_SPACE(SUPER_D16) | 0xff000100), ==,
                    0x1122);
    g_assert_cmphex(qtest_readw(qts, VME_SPACE(SUPER_D16) | 0xff000102), ==,
                    0x3344);
    g_assert_cmphex(qtest_readb(qts, VME_SPACE(SUPER_D16) | 0xff000103), ==,
                    0x44);
    qtest_quit(qts);
}

/* 4-byte accesses to a 16-bit space, and 8-byte accesses, make no cycle. */
static void test_widths(void)
{
    QTestState *qts = qtest_initf(
        "%s -device vme-testdev,id=td,bus=vme.0,slot=2,base=0x800000", machine);
    uint64_t d16 = VME_SPACE(SUPER_D16) | 0xff800000;
    uint64_t d32 = VME_SPACE(SUPER_D32) | 0xff800000;

    qtest_writel(qts, d32, 0x55667788);
    g_assert_cmpuint(accesses(qts, "td"), ==, 1);
    qtest_writel(qts, d16, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, d16), ==, 0);
    qtest_writeq(qts, d32, 0x0102030405060708ULL);
    g_assert_cmphex(qtest_readq(qts, d32), ==, 0);
    g_assert_cmpuint(accesses(qts, "td"), ==, 1);
    g_assert_cmphex(qtest_readl(qts, d32), ==, 0x55667788);
    qtest_quit(qts);
}

/*
 * Start QEMU with 'devices' and expect it to exit with a failure that
 * names 'message' within 30 seconds; a QEMU that starts is killed.
 */
static void assert_startup_fails(const char *devices, const char *message)
{
    g_autofree char *cmd = g_strdup_printf(
        "%s %s -accel qtest -display none -nodefaults -S %s",
        qtest_qemu_binary(NULL), machine, devices);
    g_auto(GStrv) argv = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GString) out = g_string_new("");
    char buf[512];
    ssize_t n;
    GPid pid;
    int err_fd, status = 0, i;
    pid_t r = 0;

    g_assert(g_shell_parse_argv(cmd, NULL, &argv, &err));
    g_assert(g_spawn_async_with_pipes(NULL, argv, NULL,
                                      G_SPAWN_DO_NOT_REAP_CHILD |
                                      G_SPAWN_STDOUT_TO_DEV_NULL,
                                      NULL, NULL, &pid, NULL, NULL, &err_fd,
                                      &err));
    for (i = 0; i < 3000 && r != pid; i++) {
        r = waitpid(pid, &status, WNOHANG);
        if (r != pid) {
            g_usleep(10000);
        }
    }
    if (r != pid) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        close(err_fd);
        g_test_message("QEMU started with: %s", devices);
        g_assert_not_reached();
    }
    while ((n = read(err_fd, buf, sizeof(buf))) > 0) {
        g_string_append_len(out, buf, n);
    }
    close(err_fd);
    g_spawn_close_pid(pid);
    g_assert_true(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    if (!strstr(out->str, message)) {
        g_test_message("stderr: %s", out->str);
        g_assert_not_reached();
    }
}

/* Windows that overlap, or that name a reserved modifier, are refused. */
static void test_window_refusals(void)
{
    assert_startup_fails(
        "-device vme-testdev,bus=vme.0,slot=2,base=0x800000,size=0x1000"
        " -device vme-testdev,bus=vme.0,slot=3,base=0x800800,size=0x1000",
        "overlaps a window of the slave in slot 2");
    assert_startup_fails(
        "-device vme-testdev,bus=vme.0,slot=2,am-mask=0x1000000000000",
        "address modifier 0x30 is reserved");
    assert_startup_fails(
        "-device vme-testdev,bus=vme.0,slot=2,am-mask=0x2000020000000000",
        "different address widths");
    assert_startup_fails(
        "-device vme-testdev,bus=vme.0,slot=2"
        " -device vme-testdev,bus=vme.0,slot=2,base=0x1000",
        "slot 2 is taken");
}

/*
 * A cycle no slave answers completes one bus-timer period after its start:
 * a write's error reaches VFSR, and the level-15 source, exactly then.
 */
static void test_timeout(void)
{
    QTestState *qts = qtest_init(machine);

    qtest_irq_intercept_out_named(qts, VME_PATH, "sysbus-irq");
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff900000, 1);
    qtest_clock_step(qts, TIMEOUT_NS - 1);
    g_assert_false(qtest_get_irq(qts, ASYNC_IRQ));
    qtest_clock_step(qts, 1);
    g_assert_true(qtest_get_irq(qts, ASYNC_IRQ));
    g_assert_cmphex(qtest_readl(qts, VME_VFSR), ==,
                    VFSR_ERR | VFSR_TO | VFSR_S);
    g_assert_cmphex(qtest_readl(qts, VME_VFAR), ==, 0xff900000);
    qtest_quit(qts);
}

/*
 * The SS-600MP's two counter-timers, the system timer and CPU 0's, reset
 * to free-running with a period of about 2 s, so a clock step to the end
 * of the bus's time range would run their timers some 2^31 times.  A
 * limit of 0x200 counts no 500 ns period, which in QEMU's model stops a
 * counter after one expiry.
 */
static void stop_counter_timers(QTestState *qts)
{
    qtest_writel(qts, SYSTEM_TIMER_LIMIT, 0x200);
    qtest_writel(qts, CPU0_TIMER_LIMIT, 0x200);
}

/*
 * The bus's time range ends at 2^62 ns: a cycle that starts there ends at
 * once in a bus error that reaches no slave, its advance included, and a
 * bus reset there reaches none.
 */
static void test_time_limit(void)
{
    QTestState *qts = qtest_initf(
        "%s -device vme-testdev,id=td,bus=vme.0,slot=2,base=0x800000",
        machine);
    uint64_t window = VME_SPACE(SUPER_D32) | 0xff800000;
    uint64_t advances, reset_seq;

    qtest_irq_intercept_out_named(qts, VME_PATH, "sysbus-irq");
    stop_counter_timers(qts);
    /* The last nanosecond in range still reaches the slave. */
    g_assert_cmpint(qtest_clock_set(qts, TIME_LIMIT_NS - 1), ==,
                    TIME_LIMIT_NS - 1);
    qtest_writel(qts, window, 0x12345678);
    g_assert_cmpuint(accesses(qts, "td"), ==, 1);
    advances = qom_get_uint(qts, "td", "advances");
    reset_seq = qom_get_uint(qts, "td", "last-reset-seq");

    qtest_clock_step(qts, 1);
    g_assert_cmphex(qtest_readl(qts, window), ==, 0);
    qtest_writel(qts, window, 1);
    /* The write's bus error completes at once. */
    g_assert_true(qtest_get_irq(qts, ASYNC_IRQ));
    g_assert_cmphex(qtest_readl(qts, VME_VFSR), ==,
                    VFSR_BERR | VFSR_ERR | VFSR_S);
    qtest_writel(qts, VME_CONTROL, CTL_R);
    g_assert_cmpuint(accesses(qts, "td"), ==, 1);
    g_assert_cmpuint(qom_get_uint(qts, "td", "advances"), ==, advances);
    g_assert_cmpuint(qom_get_uint(qts, "td", "last-reset-seq"), ==,
                     reset_seq);
    qtest_quit(qts);
}

/*
 * The bus calls every slave's advance, in slot order, before every cycle,
 * with the cycle's start, and before every bus reset; then the reset
 * reaches the slaves in slot order.
 */
static void test_advance_and_reset(void)
{
    QTestState *qts = qtest_initf(
        "%s -device vme-testdev,id=s2,bus=vme.0,slot=2,base=0x800000,"
        "delay-ns=1000"
        " -device vme-testdev,id=s3,bus=vme.0,slot=3,base=0x900000",
        machine);
    uint64_t adv2 = qom_get_uint(qts, "s2", "advances");
    uint64_t adv3 = qom_get_uint(qts, "s3", "advances");
    int64_t now = qtest_clock_step(qts, 5000);

    /* A cycle no slave answers. */
    qtest_readl(qts, VME_SPACE(SUPER_D32) | 0xffa00000);
    g_assert_cmpuint(qom_get_uint(qts, "s2", "advances"), ==, adv2 + 1);
    g_assert_cmpuint(qom_get_uint(qts, "s3", "advances"), ==, adv3 + 1);
    g_assert_cmpint(qom_get_uint(qts, "s2", "last-advance-ns"), ==,
                    now);
    g_assert_cmpuint(qom_get_uint(qts, "s2", "last-advance-seq"), <,
                     qom_get_uint(qts, "s3", "last-advance-seq"));

    /*
     * The previous cycle keeps the bus busy until its completion, one
     * period later; a write to slot 2 starts then and keeps it busy for
     * slot 2's delay; the read of slot 3 starts after that.
     */
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff800000, 7);
    g_assert_cmpint(qom_get_uint(qts, "s3", "last-advance-ns"), ==,
                    now + TIMEOUT_NS);
    qtest_readl(qts, VME_SPACE(SUPER_D32) | 0xff900000);
    g_assert_cmpint(qom_get_uint(qts, "s3", "last-advance-ns"), ==,
                    now + TIMEOUT_NS + 1000);
    g_assert_cmpuint(qom_get_uint(qts, "s2", "advances"), ==, adv2 + 3);
    g_assert_cmpuint(qom_get_uint(qts, "s3", "advances"), ==, adv3 + 3);

    /* A bus reset by the control register's R bit, 0 to 1. */
    qtest_writel(qts, VME_CONTROL, CTL_R);
    g_assert_cmpuint(qom_get_uint(qts, "s2", "advances"), ==, adv2 + 4);
    g_assert_cmpuint(qom_get_uint(qts, "s3", "advances"), ==, adv3 + 4);
    g_assert_cmpuint(qom_get_uint(qts, "s3", "last-advance-seq"), <,
                     qom_get_uint(qts, "s2", "last-reset-seq"));
    g_assert_cmpuint(qom_get_uint(qts, "s2", "last-reset-seq"), <,
                     qom_get_uint(qts, "s3", "last-reset-seq"));
    /* R staying 1 resets nothing. */
    qtest_writel(qts, VME_CONTROL, CTL_R);
    g_assert_cmpuint(qom_get_uint(qts, "s2", "advances"), ==, adv2 + 4);
    qtest_quit(qts);
}

/*
 * Two slaves request the same level: the line is the OR of their
 * requests, and acknowledge cycles reach them in slot order.  The vector
 * registers run a cycle only for a one-byte read with A<0> set at a
 * nonzero level.
 */
static void test_iack(void)
{
    QTestState *qts = qtest_initf(
        "%s -device vme-testdev,id=s2,bus=vme.0,slot=2,base=0x800000,"
        "irq-level=3,vector=0x42"
        " -device vme-testdev,id=s3,bus=vme.0,slot=3,base=0x900000,"
        "irq-level=3,vector=0x43",
        machine);
    const int line = 2;             /* level 3 */
    const uint64_t iack3 = VME_IACK + (3 << 1) + 1;

    qtest_irq_intercept_out_named(qts, VME_PATH, "sysbus-irq");
    g_assert_false(qtest_get_irq(qts, line));
    /* A write to the last word of a test slave's window requests. */
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff800ffc, 1);
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff900ffc, 1);
    g_assert_true(qtest_get_irq(qts, line));

    /* No cycle: A<0> clear, two bytes wide, level 0. */
    g_assert_cmphex(qtest_readb(qts, iack3 - 1), ==, 0);
    g_assert_cmphex(qtest_readw(qts, iack3 - 1), ==, 0);
    g_assert_cmphex(qtest_readb(qts, VME_IACK + 1), ==, 0);
    g_assert_cmpuint(accesses(qts, "s2"), ==, 1);
    g_assert_cmpuint(accesses(qts, "s3"), ==, 1);

    g_assert_cmphex(qtest_readb(qts, iack3), ==, 0x42);
    g_assert_true(qtest_get_irq(qts, line));
    g_assert_cmphex(qtest_readb(qts, iack3), ==, 0x43);
    g_assert_false(qtest_get_irq(qts, line));
    /* Nobody claims it now: the bus timer ends the cycle. */
    g_assert_cmphex(qtest_readb(qts, iack3), ==, 0);
    g_assert_cmpuint(accesses(qts, "s2"), ==, 2);
    g_assert_cmpuint(accesses(qts, "s3"), ==, 2);

    /* A bus reset releases every request. */
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff900ffc, 1);
    g_assert_true(qtest_get_irq(qts, line));
    qtest_writel(qts, VME_CONTROL, CTL_R);
    g_assert_false(qtest_get_irq(qts, line));
    qtest_quit(qts);
}

/*
 * VFSR and VFAR capture the first write error, ME notes another, a write
 * to VFSR clears both and releases the level-15 source, and a VFSR read
 * waits for the write buffer.
 */
static void test_vfsr(void)
{
    QTestState *qts = qtest_initf(
        "%s -device vme-testdev,id=td,bus=vme.0,slot=2,base=0x800000,"
        "berr-addr=0x800100,delay-ns=5000",
        machine);

    qtest_irq_intercept_out_named(qts, VME_PATH, "sysbus-irq");
    /* A byte write ending in a bus error 5 us from now. */
    qtest_writeb(qts, VME_SPACE(SUPER_D32) | 0xff800100, 1);
    g_assert_false(qtest_get_irq(qts, ASYNC_IRQ));
    /* The read waits for the buffer and sees the error. */
    g_assert_cmphex(qtest_readl(qts, VME_VFSR), ==,
                    VFSR_SIZ_BYTE | VFSR_BERR | VFSR_ERR | VFSR_S);
    g_assert_cmphex(qtest_readl(qts, VME_VFAR), ==, 0xff800100);
    g_assert_true(qtest_get_irq(qts, ASYNC_IRQ));

    /* A second error, from user space: frozen registers, ME. */
    qtest_writel(qts, VME_SPACE(1) | 0xff900000, 1);
    qtest_clock_step(qts, 2 * TIMEOUT_NS);
    g_assert_cmphex(qtest_readl(qts, VME_VFSR), ==,
                    VFSR_SIZ_BYTE | VFSR_BERR | VFSR_ERR | VFSR_S | VFSR_ME);
    g_assert_cmphex(qtest_readl(qts, VME_VFAR), ==, 0xff800100);

    qtest_writel(qts, VME_VFSR, 0);
    g_assert_cmphex(qtest_readl(qts, VME_VFSR), ==, 0);
    g_assert_false(qtest_get_irq(qts, ASYNC_IRQ));

    /* The next error is captured again, with the user space's S clear. */
    qtest_writel(qts, VME_SPACE(1) | 0xff900000, 1);
    qtest_clock_step(qts, TIMEOUT_NS);
    g_assert_cmphex(qtest_readl(qts, VME_VFSR), ==, VFSR_TO | VFSR_ERR);
    g_assert_true(qtest_get_irq(qts, ASYNC_IRQ));
    qtest_quit(qts);
}

/* The QOM path of the one device of type 'type' in /machine/unattached. */
static char *unattached_path(QTestState *qts, const char *type)
{
    g_autofree char *child = g_strdup_printf("child<%s>", type);
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'qom-list', 'arguments': "
                           "{ 'path': '/machine/unattached' } }");
    QListEntry *e;
    char *path = NULL;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(rsp, "return"), e) {
        QDict *prop = qobject_to(QDict, qlist_entry_obj(e));

        if (!strcmp(qdict_get_str(prop, "type"), child)) {
            g_assert(!path);
            path = g_strdup_printf("/machine/unattached/%s",
                                   qdict_get_str(prop, "name"));
        }
    }
    qobject_unref(rsp);
    g_assert(path);
    return path;
}

/*
 * Intercept the interrupt controller's outputs to the CPUs.  Output n
 * drives input n % 16 of CPU n / 16 (sun4m.c, slavio_intctl_init), so
 * qtest_get_irq(qts, L) is the controller's output for CPU 0's SPARC
 * level L.  The intercept replaces the outputs' connections, so the CPUs
 * receive no interrupt for the rest of the test, and the wiring from an
 * output to a CPU's "pil" input is not covered: qtest cannot intercept
 * a named input list such as "pil".  Returns the controller's QOM path.
 */
static char *intercept_cpu_levels(QTestState *qts)
{
    char *intctl = unattached_path(qts, "slavio_intctl");

    qtest_irq_intercept_out_named(qts, intctl, "sysbus-irq");
    return intctl;
}

/*
 * Assert that the system interrupt controller's mask, intregm_disabled,
 * is 'disabled', as the monitor's "info pic" shows it.  An ITMR read
 * cannot show it: it reads the bits the controller does not implement
 * as 0.
 */
static void assert_system_mask(QTestState *qts, uint32_t disabled)
{
    g_autofree char *pic = qtest_hmp(qts, "info pic");
    g_autofree char *want = g_strdup_printf("disabled 0x%08x", disabled);

    if (!strstr(pic, want)) {
        g_test_message("info pic: %s", pic);
        g_assert_not_reached();
    }
}

/*
 * The slave that requests VME level L in test_interrupt_delivery: a window
 * of LEVEL_SIZE bytes at A24 address LEVEL_BASE(L), answering vme-testdev's
 * default modifier, A24 supervisor data.
 */
#define LEVEL_BASE(level)   (0x800000 + ((level) << 16))
#define LEVEL_SIZE          0x1000

/*
 * A request at each VME level L travels from a slave through system
 * interrupt bit L - 1 [Sun-4M System Architecture 5.7.3.1] to the
 * controller's output for CPU 0 at SPARC level 2, 3, 5, 7, 9, 11 or 13
 * for L = 1 to 7 [6.3]: the bit shows the request pending, the output is
 * raised only while neither the
 * bit's mask nor Mask All is set, and the acknowledge cycle returns the
 * slave's vector and releases the request.  Level 1 reaches bit 0 through
 * the OR gate it shares with the M48T08, whose model never asserts its
 * interrupt.  Reset leaves the VME mask bits clear, as it leaves every
 * mask bit the controller implements.
 */
static void test_interrupt_delivery(void)
{
    static const int pil[VME_LEVELS + 1] = { 0, 2, 3, 5, 7, 9, 11, 13 };
    g_autoptr(GString) args = g_string_new(machine);
    g_autofree char *intctl = NULL;
    QTestState *qts;
    int level;

    for (level = 1; level <= VME_LEVELS; level++) {
        g_string_append_printf(args,
                               " -device vme-testdev,bus=vme.0,slot=%d,"
                               "base=0x%x,size=0x%x,irq-level=%d,vector=0x%x",
                               level + 1, LEVEL_BASE(level), LEVEL_SIZE,
                               level, 0x80 + level);
    }
    qts = qtest_init(args->str);
    intctl = intercept_cpu_levels(qts);
    assert_system_mask(qts, 0x0fa20000);

    for (level = 1; level <= VME_LEVELS; level++) {
        /*
         * A write to the last word of the slave's window requests its
         * level; PA<31:24> = 0xFF selects A24 space (test_decode).
         */
        uint64_t request = VME_SPACE(SUPER_D32) | 0xff000000 |
                           (LEVEL_BASE(level) + LEVEL_SIZE - 4);
        uint64_t iack = VME_IACK + (level << 1) + 1;
        uint32_t bit = SINTR_VME(level);

        qtest_writel(qts, INTCTLM_600MP + ITMR_SET, bit);
        g_assert_cmphex(qtest_readl(qts, INTCTLM_600MP + ITMR), ==, bit);
        qtest_writel(qts, request, 1);
        g_assert_cmphex(qtest_readl(qts, INTCTLM_600MP + SIPR) &
                        SINTR_VME_ALL, ==, bit);
        g_assert_false(qtest_get_irq(qts, pil[level]));

        qtest_writel(qts, INTCTLM_600MP + ITMR_CLEAR, bit);
        g_assert_cmphex(qtest_readl(qts, INTCTLM_600MP + ITMR), ==, 0);
        g_assert_true(qtest_get_irq(qts, pil[level]));
        qtest_writel(qts, INTCTLM_600MP + ITMR_SET, SINTR_MA);
        g_assert_false(qtest_get_irq(qts, pil[level]));
        qtest_writel(qts, INTCTLM_600MP + ITMR_CLEAR, SINTR_MA);
        g_assert_true(qtest_get_irq(qts, pil[level]));

        g_assert_cmphex(qtest_readb(qts, iack), ==, 0x80 + level);
        g_assert_cmphex(qtest_readl(qts, INTCTLM_600MP + SIPR) &
                        SINTR_VME_ALL, ==, 0);
        g_assert_false(qtest_get_irq(qts, pil[level]));
    }
    qtest_quit(qts);
}

/*
 * A sun4m machine without a VMEbus interface keeps system interrupt bits
 * 6:0 as slavio_intctl does without "vme-levels": masked from reset on,
 * read as 0 in ITMR, and deaf to its clear address.  A source on bit 2,
 * driven here at the controller's input, shows in SIPR but never raises
 * the controller's output for CPU 0's level 5.
 */
static void test_no_vme_interrupts(void)
{
    static const struct {
        const char *machine;
        uint64_t intctlm;
    } machines[] = {
        { "SS-5", 0x71e10000 },
        { "SS-10", 0xff1410000ULL },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(machines); i++) {
        uint64_t intctlm = machines[i].intctlm;
        QTestState *qts = qtest_initf("-machine %s", machines[i].machine);
        g_autofree char *intctl = intercept_cpu_levels(qts);

        assert_system_mask(qts, 0x0fa2007f);
        qtest_set_irq_in(qts, intctl, NULL, 2, 1);
        g_assert_cmphex(qtest_readl(qts, intctlm + SIPR) & SINTR_VME_ALL, ==,
                        1u << 2);
        g_assert_cmphex(qtest_readl(qts, intctlm + ITMR) & SINTR_VME_ALL, ==,
                        0);
        qtest_writel(qts, intctlm + ITMR_CLEAR, SINTR_VME_ALL | SINTR_MA);
        g_assert_false(qtest_get_irq(qts, 5));
        assert_system_mask(qts, 0x0fa2007f);
        qtest_quit(qts);
    }
}

static void assert_hotplug_error(QDict *rsp)
{
    const char *desc;

    g_assert(qdict_haskey(rsp, "error"));
    desc = qdict_get_str(qdict_get_qdict(rsp, "error"), "desc");
    if (!strstr(desc, "hotplug")) {
        g_test_message("error: %s", desc);
        g_assert_not_reached();
    }
    qobject_unref(rsp);
}

/* The bus has no hot-plug handler: device_add and device_del fail. */
static void test_no_hotplug(void)
{
    QTestState *qts = qtest_initf(
        "%s -device vme-testdev,id=td,bus=vme.0,slot=2,base=0x800000", machine);
    QDict *rsp;

    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': "
                    "{ 'driver': 'vme-testdev', 'bus': 'vme.0', 'slot': 3,"
                    " 'base': 9437184 } }");
    assert_hotplug_error(rsp);
    rsp = qtest_qmp(qts, "{ 'execute': 'device_del', 'arguments': "
                    "{ 'id': 'td' } }");
    assert_hotplug_error(rsp);
    qtest_writel(qts, VME_SPACE(SUPER_D32) | 0xff800000, 9);
    g_assert_cmphex(qtest_readl(qts, VME_SPACE(SUPER_D32) | 0xff800000), ==, 9);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sun4m-vme/decode", test_decode);
    qtest_add_func("/sun4m-vme/widths", test_widths);
    qtest_add_func("/sun4m-vme/window-refusals", test_window_refusals);
    qtest_add_func("/sun4m-vme/timeout", test_timeout);
    qtest_add_func("/sun4m-vme/time-limit", test_time_limit);
    qtest_add_func("/sun4m-vme/advance-and-reset", test_advance_and_reset);
    qtest_add_func("/sun4m-vme/iack", test_iack);
    qtest_add_func("/sun4m-vme/vfsr", test_vfsr);
    qtest_add_func("/sun4m-vme/interrupt-delivery", test_interrupt_delivery);
    qtest_add_func("/sun4m-vme/no-vme-interrupts", test_no_vme_interrupts);
    qtest_add_func("/sun4m-vme/no-hotplug", test_no_hotplug);

    return g_test_run();
}
