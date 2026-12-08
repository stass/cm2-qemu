/*
 * QTest testcase for vme-remote
 *
 * The SS-600MP machine under the qtest accelerator, with a vme-remote
 * device on its VME bus.  The server runs on a thread of this test and
 * plays the other side of the vme-remote protocol
 * (docs/interop/vme-remote.rst) on a socket character device that QEMU
 * connects to a UNIX socket path; it must answer while the test's main
 * thread waits for QEMU.  It logs every frame QEMU sends and answers by a
 * policy each test chooses.  qtest's own accesses to the device's window
 * make the bus cycles, and its clock steps make the yields.
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <poll.h>
#include <sys/wait.h>
#include "libqtest.h"
#include "qemu/bswap.h"

#define VME_SUPER_D32       0xd00000000ULL  /* supervisor, 32-bit data */
#define VME_IACK            0xfd0000000ULL  /* the interrupt vector registers */
#define WINDOW_PA           (VME_SUPER_D32 | 0xff800000)  /* A24 0x800000 */
#define WINDOW_BASE         0x800000
#define WINDOW_SIZE         0x10000
#define AM_MASK             (1ULL << 0x3d)  /* A24 supervisory data */
#define BUS_TIMEOUT_NS      204800          /* the SS-600MP's bus timer */
#define QUANTUM_NS          100000
#define TIME_LIMIT_NS       (INT64_C(1) << 62)
#define INTERVAL_MAX_NS     (INT64_C(1) << 60)

/* The limit registers of the counter-timers, at PA 0xF_F130_0000. */
#define SYSTEM_TIMER_LIMIT  0xff1310000ULL
#define CPU0_TIMER_LIMIT    0xff1300000ULL

/* Frame types, sizes and fields (docs/interop/vme-remote.rst). */
#define HELLO               0x01
#define ACCESS              0x02
#define YIELD               0x03
#define DETACH              0x04
#define BYE                 0x05
#define HELLO_REPLY         0x81
#define REPLY               0x82
#define HDR_LEN             16
#define HELLO_LEN           112
#define HELLO_REPLY_LEN     296
#define REPLY_LEN           40
#define PAUSABLE            0x04
#define KIND_READ           1
#define KIND_WRITE          2
#define KIND_IACK           3
#define KIND_RESET          4
#define STATUS_OK           0
#define STATUS_PASS         3
#define STATUS_DISCONNECT   4

#define MAX_FRAMES          64
#define WAIT_US             (60 * G_USEC_PER_SEC)

/* One frame QEMU sent, decoded. */
typedef struct Frame {
    uint8_t type;
    uint8_t flags;
    uint64_t seq;
    uint64_t stamp;             /* HELLO's start_ns, BYE's final_ns */
    uint8_t kind;
    uint8_t width;
    uint8_t am;
    uint8_t level;
    uint32_t address;
    uint32_t data;
    uint8_t reason;             /* DETACH */
} Frame;

typedef struct Server Server;

/*
 * How the server answers an ACCESS that awaits a reply, or a YIELD: fill
 * 'reply' (REPLY_LEN bytes, the header already set) and return true, or
 * return false to close the connection without answering.
 */
typedef bool (*AnswerFn)(Server *sv, const Frame *f, uint8_t *reply);

struct Server {
    char *dir;
    char *path;
    int listen_fd;
    int fd;
    GThread *thread;
    uint8_t hello_reply[HELLO_REPLY_LEN];
    AnswerFn answer;
    uint8_t irq;                /* the levels every reply requests */
    uint32_t read_data;         /* what a read returns */
    unsigned answered;          /* frames answered so far */

    GMutex lock;
    GCond changed;
    uint8_t hello[HELLO_LEN];   /* HELLO as QEMU sent it */
    Frame frames[MAX_FRAMES];
    unsigned nframes;
    bool ended;                 /* the connection ended */
};

static bool read_exact(int fd, uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = read(fd, buf, len);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        buf += n;
        len -= n;
    }
    return true;
}

static void write_exact(int fd, const uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        g_assert_cmpint(n, >, 0);
        buf += n;
        len -= n;
    }
}

static void put_header(uint8_t *f, uint8_t type, uint8_t flags, uint16_t len,
                       uint64_t seq)
{
    memcpy(f, "VMER", 4);
    f[4] = type;
    f[5] = flags;
    stw_le_p(f + 6, len);
    stq_le_p(f + 8, seq);
}

static size_t frame_len(uint8_t type)
{
    switch (type) {
    case HELLO:
        return HELLO_LEN;
    case ACCESS:
        return 40;
    case YIELD:
    case BYE:
        return 24;
    case DETACH:
        return 32;
    default:
        return 0;
    }
}

/* The default answer: OK at the stamp, read data, a vector, or PASS. */
static bool answer_ok(Server *sv, const Frame *f, uint8_t *reply)
{
    uint8_t status = STATUS_OK;
    uint32_t data = 0;

    if (f->type == ACCESS && f->kind == KIND_READ) {
        data = sv->read_data & (f->width == 4 ? 0xffffffffu
                                              : (1u << (8 * f->width)) - 1);
    } else if (f->type == ACCESS && f->kind == KIND_IACK) {
        if (sv->irq & (1u << (f->level - 1))) {
            data = 0x40 + f->level;
        } else {
            status = STATUS_PASS;
        }
    }
    stq_le_p(reply + 16, f->stamp);
    reply[24] = status;
    reply[25] = sv->irq;
    stl_le_p(reply + 28, data);
    return true;
}

static void record(Server *sv, const Frame *f)
{
    g_mutex_lock(&sv->lock);
    g_assert_cmpuint(sv->nframes, <, MAX_FRAMES);
    sv->frames[sv->nframes++] = *f;
    g_cond_broadcast(&sv->changed);
    g_mutex_unlock(&sv->lock);
}

/* Serve one connection until it ends. */
static gpointer server_thread(gpointer opaque)
{
    Server *sv = opaque;
    struct pollfd pfd = { .fd = sv->listen_fd, .events = POLLIN };
    uint8_t f[HELLO_LEN];

    if (poll(&pfd, 1, 60000) == 1) {
        sv->fd = accept(sv->listen_fd, NULL, NULL);
    }
    while (sv->fd >= 0 && read_exact(sv->fd, f, HDR_LEN)) {
        Frame fr = {
            .type = f[4],
            .flags = f[5],
            .seq = ldq_le_p(f + 8),
        };
        size_t len = frame_len(fr.type);
        uint8_t reply[REPLY_LEN] = { 0 };

        g_assert(memcmp(f, "VMER", 4) == 0);
        g_assert_cmpuint(len, !=, 0);
        g_assert_cmpuint(lduw_le_p(f + 6), ==, len);
        if (!read_exact(sv->fd, f + HDR_LEN, len - HDR_LEN)) {
            break;
        }
        fr.stamp = ldq_le_p(f + 16);
        if (fr.type == HELLO) {
            fr.stamp = ldq_le_p(f + 56);
            memcpy(sv->hello, f, HELLO_LEN);
        } else if (fr.type == ACCESS) {
            fr.kind = f[24];
            fr.width = f[25];
            fr.am = f[26];
            fr.level = f[27];
            fr.address = ldl_le_p(f + 28);
            fr.data = ldl_le_p(f + 32);
        } else if (fr.type == DETACH) {
            fr.reason = f[24];
        }
        record(sv, &fr);

        if (fr.type == HELLO) {
            write_exact(sv->fd, sv->hello_reply, HELLO_REPLY_LEN);
            if (sv->hello_reply[20] != 0) {
                break;          /* a refusal: the server closes */
            }
        } else if (fr.type == YIELD || (fr.type == ACCESS && !(fr.flags & 1))) {
            put_header(reply, REPLY, 0, REPLY_LEN, fr.seq);
            if (!sv->answer(sv, &fr, reply)) {
                break;
            }
            sv->answered++;
            write_exact(sv->fd, reply, REPLY_LEN);
        }
    }
    if (sv->fd >= 0) {
        close(sv->fd);
    }
    g_mutex_lock(&sv->lock);
    sv->ended = true;
    g_cond_broadcast(&sv->changed);
    g_mutex_unlock(&sv->lock);
    return NULL;
}

/* A server that accepts HELLO and answers every frame with answer_ok. */
static Server *server_new(void)
{
    Server *sv = g_new0(Server, 1);
    g_autoptr(GError) err = NULL;

    sv->dir = g_dir_make_tmp("vme-remote-test-XXXXXX", &err);
    g_assert_no_error(err);
    sv->path = g_strdup_printf("%s/server.sock", sv->dir);
    sv->listen_fd = qtest_socket_server(sv->path);
    sv->fd = -1;
    sv->answer = answer_ok;
    g_mutex_init(&sv->lock);
    g_cond_init(&sv->changed);
    put_header(sv->hello_reply, HELLO_REPLY, 0, HELLO_REPLY_LEN, 1);
    stw_le_p(sv->hello_reply + 16, 1);  /* major */
    stw_le_p(sv->hello_reply + 18, 1);  /* minor */
    return sv;
}

static void server_set_image_default(Server *sv, uint32_t value)
{
    stl_le_p(sv->hello_reply + 32, value);
}

static void server_add_image_entry(Server *sv, uint32_t mask, uint32_t match,
                                   uint32_t value)
{
    uint8_t *e = sv->hello_reply + 104 + 12 * sv->hello_reply[24]++;

    stl_le_p(e, mask);
    stl_le_p(e + 4, match);
    stl_le_p(e + 8, value);
}

/*
 * Refuse HELLO.  A refusal of the major comes from a server of major 2
 * whose highest minor is 7, and the bytes after its field, which major 2
 * lays out, are not zero.
 */
static void server_refuse(Server *sv, uint8_t status, uint8_t field)
{
    memset(sv->hello_reply + 16, 0, HELLO_REPLY_LEN - 16);
    if (status == 1) {
        stw_le_p(sv->hello_reply + 16, 2);
        stw_le_p(sv->hello_reply + 18, 7);
        memset(sv->hello_reply + 22, 0xa5, HELLO_REPLY_LEN - 22);
    } else {
        stw_le_p(sv->hello_reply + 16, 1);
        stw_le_p(sv->hello_reply + 18, 1);
    }
    sv->hello_reply[20] = status;
    sv->hello_reply[21] = field;
}

static void server_start(Server *sv)
{
    sv->thread = g_thread_new("vme-remote-server", server_thread, sv);
}

/* Wait until the server has logged 'n' frames; false if it ended first. */
static bool server_wait_frames(Server *sv, unsigned n)
{
    gint64 deadline = g_get_monotonic_time() + WAIT_US;
    bool ok;

    g_mutex_lock(&sv->lock);
    while (sv->nframes < n && !sv->ended &&
           g_cond_wait_until(&sv->changed, &sv->lock, deadline)) {
        continue;
    }
    ok = sv->nframes >= n;
    g_mutex_unlock(&sv->lock);
    return ok;
}

static void server_wait_end(Server *sv)
{
    gint64 deadline = g_get_monotonic_time() + WAIT_US;

    g_mutex_lock(&sv->lock);
    while (!sv->ended &&
           g_cond_wait_until(&sv->changed, &sv->lock, deadline)) {
        continue;
    }
    g_assert_true(sv->ended);
    g_mutex_unlock(&sv->lock);
}

static Frame server_frame(Server *sv, unsigned i)
{
    Frame f;

    g_mutex_lock(&sv->lock);
    g_assert_cmpuint(i, <, sv->nframes);
    f = sv->frames[i];
    g_mutex_unlock(&sv->lock);
    return f;
}

static unsigned server_nframes(Server *sv)
{
    unsigned n;

    g_mutex_lock(&sv->lock);
    n = sv->nframes;
    g_mutex_unlock(&sv->lock);
    return n;
}

static void server_free(Server *sv)
{
    g_thread_join(sv->thread);
    close(sv->listen_fd);
    unlink(sv->path);
    rmdir(sv->dir);
    g_free(sv->path);
    g_free(sv->dir);
    g_mutex_clear(&sv->lock);
    g_cond_clear(&sv->changed);
    g_free(sv);
}

/* The device's options, connected to the server 'sv'. */
static char *device_args(Server *sv, int64_t quantum_ns)
{
    return g_strdup_printf(
        "-machine SS-600MP"
        " -chardev socket,id=vr,path=%s"
        " -device vme-remote,id=remote,bus=vme.0,slot=2,chardev=vr,"
        "base=0x%x,size=0x%x,am-mask=0x%llx,quantum-ns=%" PRId64,
        sv->path, WINDOW_BASE, WINDOW_SIZE, AM_MASK, quantum_ns);
}

static QTestState *start(Server *sv, int64_t quantum_ns)
{
    g_autofree char *args = device_args(sv, quantum_ns);

    server_start(sv);
    return qtest_init(args);
}

/*
 * The machine's two counter-timers reset to free-running with a period of
 * about 2 s, so a clock step to the end of the time range would run their
 * timers some 2^31 times.  A limit of 0x200 counts no 500 ns period, which
 * in QEMU's model stops a counter after one expiry.
 */
static void stop_counter_timers(QTestState *qts)
{
    qtest_writel(qts, SYSTEM_TIMER_LIMIT, 0x200);
    qtest_writel(qts, CPU0_TIMER_LIMIT, 0x200);
}

static void assert_frame(const Frame *f, uint8_t type, uint8_t kind,
                         uint64_t stamp)
{
    g_assert_cmphex(f->type, ==, type);
    g_assert_cmpuint(f->kind, ==, kind);
    g_assert_cmpuint(f->stamp, ==, stamp);
}

/*
 * HELLO states the device's parameters; the reset with which QEMU starts
 * the machine sends a RESET; and QEMU's exit sends BYE with the clock.
 */
static void test_hello(void)
{
    Server *sv = server_new();
    QTestState *qts = start(sv, QUANTUM_NS);
    const uint8_t *h = sv->hello;
    Frame f;
    int i;

    g_assert_true(server_wait_frames(sv, 2));
    f = server_frame(sv, 0);
    g_assert_cmphex(f.type, ==, HELLO);
    g_assert_cmpuint(f.flags, ==, 0);
    g_assert_cmpuint(f.seq, ==, 1);
    g_assert_cmpuint(lduw_le_p(h + 16), ==, 1);             /* major */
    g_assert_cmpuint(lduw_le_p(h + 18), ==, 1);             /* minor */
    g_assert_cmpuint(ldl_le_p(h + 20), ==, 0);              /* qtest */
    g_assert_cmphex(ldq_le_p(h + 24), ==, AM_MASK);
    g_assert_cmphex(ldl_le_p(h + 32), ==, WINDOW_BASE);
    g_assert_cmphex(ldl_le_p(h + 36), ==, WINDOW_SIZE);
    g_assert_cmpuint(ldq_le_p(h + 40), ==, BUS_TIMEOUT_NS);
    g_assert_cmpuint(ldq_le_p(h + 48), ==, QUANTUM_NS);
    g_assert_cmpuint(ldq_le_p(h + 56), ==, 0);              /* start_ns */
    g_assert(memcmp(h + 64, "QEMU ", 5) == 0);
    for (i = 64; i < HELLO_LEN && h[i]; i++) {
        g_assert(h[i] >= 0x20 && h[i] <= 0x7e);
    }
    for (; i < HELLO_LEN; i++) {
        g_assert_cmpuint(h[i], ==, 0);
    }

    f = server_frame(sv, 1);
    assert_frame(&f, ACCESS, KIND_RESET, 0);
    g_assert_cmpuint(f.seq, ==, 2);

    qtest_clock_step(qts, 1000);
    qtest_quit(qts);
    server_wait_end(sv);
    g_assert_cmpuint(server_nframes(sv), ==, 3);
    f = server_frame(sv, 2);
    assert_frame(&f, BYE, 0, 1000);
    g_assert_cmpuint(f.seq, ==, 3);
    server_free(sv);
}

/* Start QEMU against 'sv'; it must fail, printing 'message'. */
static void assert_startup_fails(Server *sv, const char *message)
{
    g_autofree char *args = device_args(sv, QUANTUM_NS);
    g_autofree char *cmd = g_strdup_printf(
        "%s %s -accel qtest -display none -nodefaults -S",
        qtest_qemu_binary(NULL), args);
    g_auto(GStrv) argv = NULL;
    g_autoptr(GError) err = NULL;
    g_autoptr(GString) out = g_string_new("");
    char buf[512];
    ssize_t n;
    GPid pid;
    int err_fd, status = 0;

    server_start(sv);
    g_assert(g_shell_parse_argv(cmd, NULL, &argv, &err));
    g_assert(g_spawn_async_with_pipes(NULL, argv, NULL,
                                      G_SPAWN_DO_NOT_REAP_CHILD |
                                      G_SPAWN_STDOUT_TO_DEV_NULL,
                                      NULL, NULL, &pid, NULL, NULL, &err_fd,
                                      &err));
    while ((n = read(err_fd, buf, sizeof(buf))) > 0) {
        g_string_append_len(out, buf, n);
    }
    close(err_fd);
    g_assert_cmpint(waitpid(pid, &status, 0), ==, pid);
    g_spawn_close_pid(pid);
    g_assert_true(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    if (!strstr(out->str, message)) {
        g_test_message("stderr: %s", out->str);
        g_assert_not_reached();
    }
    server_wait_end(sv);
    g_assert_cmpuint(server_nframes(sv), ==, 1);
}

/*
 * A HELLO_REPLY that refuses HELLO, for its major version or for each of
 * its fields, fails the device's realize, naming the server's version or
 * the field, and QEMU exits after HELLO alone.
 */
static void test_refusals(void)
{
    static const struct {
        uint8_t field;
        const char *name;
    } fields[] = {
        { 5, "flags" }, { 20, "instruction_ns" }, { 24, "am_mask" },
        { 32, "base" }, { 36, "size" }, { 40, "bus_timeout_ns" },
        { 48, "quantum_ns" }, { 56, "start_ns" },
    };
    Server *sv = server_new();
    size_t i;

    server_refuse(sv, 1, 0);
    assert_startup_fails(sv,
                         "does not speak major version 1 (it speaks 2.7)");
    server_free(sv);
    for (i = 0; i < ARRAY_SIZE(fields); i++) {
        g_autofree char *msg = g_strdup_printf(
            "does not accept HELLO's %s (offset %u)", fields[i].name,
            fields[i].field);

        sv = server_new();
        server_refuse(sv, 2, fields[i].field);
        assert_startup_fails(sv, msg);
        server_free(sv);
    }
}

/* Reads complete 1,000 ns after their stamps. */
static bool answer_slow_reads(Server *sv, const Frame *f, uint8_t *reply)
{
    answer_ok(sv, f, reply);
    if (f->type == ACCESS && f->kind == KIND_READ) {
        stq_le_p(reply + 16, f->stamp + 1000);
    }
    return true;
}

/*
 * qtest's reads, writes and acknowledges in the window make ACCESS
 * frames; a read returns the server's data at its completion, and the
 * bus starts the next cycle no earlier.  An acknowledge goes out only at a
 * level the server requests.
 */
static void test_cycles(void)
{
    Server *sv = server_new();
    QTestState *qts;
    Frame f;

    sv->answer = answer_slow_reads;
    sv->irq = 1u << 2;          /* level 3 */
    sv->read_data = 0xcafef00d;
    qts = start(sv, QUANTUM_NS);
    g_assert_true(server_wait_frames(sv, 2));

    qtest_writel(qts, WINDOW_PA + 4, 0x11223344);
    f = server_frame(sv, 2);
    assert_frame(&f, ACCESS, KIND_WRITE, 0);
    g_assert_cmpuint(f.width, ==, 4);
    g_assert_cmphex(f.am, ==, 0x3d);
    g_assert_cmphex(f.address, ==, WINDOW_BASE + 4);
    g_assert_cmphex(f.data, ==, 0x11223344);

    g_assert_cmphex(qtest_readl(qts, WINDOW_PA + 8), ==, 0xcafef00d);
    f = server_frame(sv, 3);
    assert_frame(&f, ACCESS, KIND_READ, 0);
    g_assert_cmphex(f.address, ==, WINDOW_BASE + 8);

    /* The bus is busy until the read's completion. */
    g_assert_cmphex(qtest_readb(qts, WINDOW_PA + 1), ==, 0x0d);
    f = server_frame(sv, 4);
    assert_frame(&f, ACCESS, KIND_READ, 1000);
    g_assert_cmpuint(f.width, ==, 1);
    g_assert_cmphex(f.address, ==, WINDOW_BASE + 1);

    g_assert_cmphex(qtest_readw(qts, WINDOW_PA + 2), ==, 0xf00d);
    f = server_frame(sv, 5);
    assert_frame(&f, ACCESS, KIND_READ, 2000);
    g_assert_cmpuint(f.width, ==, 2);

    /* Level 3 is requested; level 2 is not, and passes without a frame. */
    g_assert_cmphex(qtest_readb(qts, VME_IACK + (3 << 1) + 1), ==, 0x43);
    f = server_frame(sv, 6);
    assert_frame(&f, ACCESS, KIND_IACK, 3000);
    g_assert_cmpuint(f.level, ==, 3);
    g_assert_cmpuint(f.width, ==, 1);
    g_assert_cmphex(qtest_readb(qts, VME_IACK + (2 << 1) + 1), ==, 0);
    g_assert_cmpuint(server_nframes(sv), ==, 7);

    qtest_quit(qts);
    server_wait_end(sv);
    server_free(sv);
}

/*
 * A clock step makes the yields that fall due, each one quantum after the
 * last reply; none is PAUSABLE, since they come from the test's clock
 * and not from the guest CPU.
 */
static void test_yields(void)
{
    Server *sv = server_new();
    QTestState *qts = start(sv, QUANTUM_NS);
    Frame f;
    int i;

    g_assert_true(server_wait_frames(sv, 2));
    qtest_clock_step(qts, 3 * QUANTUM_NS + 10);
    g_assert_cmpuint(server_nframes(sv), ==, 5);
    for (i = 1; i <= 3; i++) {
        f = server_frame(sv, 1 + i);
        assert_frame(&f, YIELD, 0, i * QUANTUM_NS);
        g_assert_cmpuint(f.flags & PAUSABLE, ==, 0);
    }
    /* A read stamped after the last yield moves the next one. */
    qtest_readl(qts, WINDOW_PA);
    qtest_clock_step(qts, QUANTUM_NS);
    f = server_frame(sv, 5);
    assert_frame(&f, ACCESS, KIND_READ, 3 * QUANTUM_NS + 10);
    f = server_frame(sv, 6);
    assert_frame(&f, YIELD, 0, 4 * QUANTUM_NS + 10);

    qtest_quit(qts);
    server_wait_end(sv);
    server_free(sv);
}

/* The first read is answered with DISCONNECT. */
static bool answer_disconnect(Server *sv, const Frame *f, uint8_t *reply)
{
    answer_ok(sv, f, reply);
    if (f->type == ACCESS && f->kind == KIND_READ) {
        reply[24] = STATUS_DISCONNECT;
        reply[25] = 0;
        stl_le_p(reply + 28, 0);
    }
    return true;
}

/*
 * DISCONNECT ends the exchange: the window then reads the disconnected
 * image, narrower reads its bytes in VME byte order, a write and an
 * acknowledge make no frame, and QEMU's exit sends BYE.
 */
static void test_disconnect(void)
{
    Server *sv = server_new();
    QTestState *qts;
    Frame f;

    sv->answer = answer_disconnect;
    sv->irq = 1u << 1;          /* level 2, dropped at the DISCONNECT */
    server_set_image_default(sv, 0xdeadbeef);
    server_add_image_entry(sv, 0xfffc, 0x100, 0x11223344);
    qts = start(sv, QUANTUM_NS);
    g_assert_true(server_wait_frames(sv, 2));

    g_assert_cmphex(qtest_readl(qts, WINDOW_PA), ==, 0xdeadbeef);
    g_assert_cmpuint(server_nframes(sv), ==, 3);
    g_assert_cmphex(qtest_readl(qts, WINDOW_PA + 0x100), ==, 0x11223344);
    g_assert_cmphex(qtest_readb(qts, WINDOW_PA + 0x101), ==, 0x22);
    g_assert_cmphex(qtest_readw(qts, WINDOW_PA + 0x102), ==, 0x3344);
    g_assert_cmphex(qtest_readl(qts, WINDOW_PA + 0x104), ==, 0xdeadbeef);
    qtest_writel(qts, WINDOW_PA + 0x100, 5);
    g_assert_cmphex(qtest_readl(qts, WINDOW_PA + 0x100), ==, 0x11223344);
    g_assert_cmphex(qtest_readb(qts, VME_IACK + (2 << 1) + 1), ==, 0);
    qtest_clock_step(qts, 3 * QUANTUM_NS);
    g_assert_cmpuint(server_nframes(sv), ==, 3);

    qtest_quit(qts);
    server_wait_end(sv);
    g_assert_cmpuint(server_nframes(sv), ==, 4);
    f = server_frame(sv, 3);
    assert_frame(&f, BYE, 0, 3 * QUANTUM_NS);
    server_free(sv);
}

/* The first read's reply has a bad magic. */
static bool answer_bad_magic(Server *sv, const Frame *f, uint8_t *reply)
{
    answer_ok(sv, f, reply);
    if (f->type == ACCESS && f->kind == KIND_READ) {
        reply[0] = 'X';
    }
    return true;
}

/*
 * The device rejects an invalid reply with DETACH, stamped with the frame
 * whose reply it rejects, then serves the image and sends only BYE.
 */
static void test_detach(void)
{
    Server *sv = server_new();
    QTestState *qts;
    Frame f;

    sv->answer = answer_bad_magic;
    server_set_image_default(sv, 0x0badf00d);
    qts = start(sv, QUANTUM_NS);
    g_assert_true(server_wait_frames(sv, 2));
    qtest_clock_step(qts, 500);

    g_assert_cmphex(qtest_readl(qts, WINDOW_PA + 0x10), ==, 0x0badf00d);
    g_assert_true(server_wait_frames(sv, 4));
    f = server_frame(sv, 2);
    assert_frame(&f, ACCESS, KIND_READ, 500);
    f = server_frame(sv, 3);
    assert_frame(&f, DETACH, 0, 500);
    g_assert_cmpuint(f.reason, ==, 1);
    g_assert_cmpuint(f.seq, ==, 4);
    g_assert_cmphex(qtest_readl(qts, WINDOW_PA + 0x10), ==, 0x0badf00d);

    qtest_quit(qts);
    server_wait_end(sv);
    g_assert_cmpuint(server_nframes(sv), ==, 5);
    f = server_frame(sv, 4);
    assert_frame(&f, BYE, 0, 500);
    server_free(sv);
}

/*
 * The end of the time range.  With a quantum of 2^60 ns a clock step to
 * 2^62 brings the yields at 2^60, 2^61 and 3 x 2^60; the next would be
 * stamped 2^62, so the device closes the connection without a frame, and
 * QEMU's exit sends no BYE.  From 2^62 on the bus ends every cycle in a
 * bus error before any slave sees it, so the window reads 0, not the
 * image.
 */
static void test_time_limit(void)
{
    Server *sv = server_new();
    QTestState *qts;
    Frame f;
    int i;

    server_set_image_default(sv, 0x600d600d);
    qts = start(sv, INTERVAL_MAX_NS);
    g_assert_true(server_wait_frames(sv, 2));
    stop_counter_timers(qts);

    qtest_clock_step(qts, TIME_LIMIT_NS);
    server_wait_end(sv);
    g_assert_cmpuint(server_nframes(sv), ==, 5);
    for (i = 1; i <= 3; i++) {
        f = server_frame(sv, 1 + i);
        assert_frame(&f, YIELD, 0, i * INTERVAL_MAX_NS);
    }
    g_assert_cmphex(qtest_readl(qts, WINDOW_PA), ==, 0);
    qtest_quit(qts);
    server_free(sv);
}

/*
 * BYE's clock lies below 2^62 ns too: after a DISCONNECT, with the clock
 * stepped to 2^62, QEMU's exit sends no BYE.
 */
static void test_bye_time_limit(void)
{
    Server *sv = server_new();
    QTestState *qts;

    sv->answer = answer_disconnect;
    qts = start(sv, QUANTUM_NS);
    g_assert_true(server_wait_frames(sv, 2));
    stop_counter_timers(qts);
    qtest_readl(qts, WINDOW_PA);
    g_assert_cmpuint(server_nframes(sv), ==, 3);

    qtest_clock_step(qts, TIME_LIMIT_NS);
    qtest_quit(qts);
    server_wait_end(sv);
    g_assert_cmpuint(server_nframes(sv), ==, 3);
    server_free(sv);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/vme-remote/hello", test_hello);
    qtest_add_func("/vme-remote/refusals", test_refusals);
    qtest_add_func("/vme-remote/cycles", test_cycles);
    qtest_add_func("/vme-remote/yields", test_yields);
    qtest_add_func("/vme-remote/disconnect", test_disconnect);
    qtest_add_func("/vme-remote/detach", test_detach);
    qtest_add_func("/vme-remote/time-limit", test_time_limit);
    qtest_add_func("/vme-remote/bye-time-limit", test_bye_time_limit);

    return g_test_run();
}
