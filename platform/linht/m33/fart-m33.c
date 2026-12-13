/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fart-m33: runs the M33 front end of the LinHT (firmware fart-m33.elf)
 * from the A55 and writes its events into a file, for the installation
 * check and the comparison with the front end of a PC. It is no part of
 * fartd.
 *
 *   fart-m33 [options] info            the version and clock of the firmware
 *   fart-m33 [options] status          the status page and the crash record
 *   fart-m33 [options] live            a live run from SAI1
 *   fart-m33 [options] replay FRAMES   a run over recorded radio frames
 *   fart-m33 [options] npu-load ID:PREFIX[:NAME] ...
 *                                      the networks of Vela into the table
 *                                      of the shared region (m33_npu.h):
 *                                      PREFIX.cms, PREFIX.flash and
 *                                      PREFIX.layout of vela_extract
 *   fart-m33 [options] npu-run ID [N [IN [OUT]]]
 *                                      the table into the firmware ("npu
 *                                      load"), then N jobs of network ID
 *                                      on the input of file IN (default
 *                                      the input in the arena), the
 *                                      output into file OUT
 *
 * A run writes the control page of the shared region and the settings
 * (the SETTINGS record of fart/fe_proto.h) into the down ring, sends the
 * command over RPMsg and then copies every 10 ms the new events of the up
 * ring into the output file: per event the record of fart/fe_proto.h, with
 * the sequence numbers of the events alone, and its data, the stream that
 * the back end of FART reads. The other records of the up ring (BLOCK,
 * INFO) are counted. The firmware sets cond up as the ALSA backend of
 * fartd does (fart_fe_cond_stream()), and the run has no transmitter.
 * Options:
 *
 *   -d DEV      /dev/linht-m33 (default) or /dev/mem
 *   -R DEV      the RPMsg device of the firmware (default /dev/rpmsg0)
 *   -p N        profile (default 1)
 *   -r RATE     radio frames per second (default 125000)
 *   -D N        radio rate / sample rate of the profile (default 2)
 *   -c 0|1      DC removal of cond (default 1)
 *   -b N        fart_fe_rx_config.block (default 256)
 *   -C          carrier function of the front end
 *   -W          train the equaliser of every header cold (no warm start)
 *   -L PLACE    live: eDMA ring auto (default), tcm or ocram
 *   -f FORMAT   replay: s32 (S32_LE I and Q, default) or ci16 (ci16_le as
 *               fartd records I/Q, each value shifted into the top half of
 *               the 32 bit word as SAI1 delivers it)
 *   -k HZ       the M33 clock that the run needs (default any)
 *   -t SECONDS  length of the run (live default 10, replay: the recording)
 *   -o FILE     events (default events.fev)
 *
 * live needs SAI1 bound to the module linht-m33 and the SX1255 in receive
 * state through the RF path helper; replay needs neither.
 */
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "fart/fe_proto.h"
#include "m33_npu.h"
#include "m33_ring.h"
#include "m33_shm.h"

static volatile uint32_t *shm;
#define W(off) (&shm[(off) / 4u])

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void put_words(uint32_t off, const void *src, size_t n)
{
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        memcpy(&w, s + i, n - i < 4 ? n - i : 4);
        *W(off + i) = w;
    }
}

static void get_words(void *dst, uint32_t off, size_t n)
{
    uint8_t *d = dst;
    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = *W(off + i);
        memcpy(d + i, &w, n - i < 4 ? n - i : 4);
    }
}

/* The status page by its sequence count */
static int read_status(struct linht_m33_status *s)
{
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = *W(LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status, seq));
        if (a & 1u)
            continue;
        __sync_synchronize();
        get_words(s, LINHT_M33_STATUS_OFF, sizeof(*s));
        __sync_synchronize();
        if (*W(LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status, seq)) == a)
            return 0;
    }
    return -1;
}

/* One command over RPMsg and its reply */
static int rpmsg_open(const char *dev, const char *cmd)
{
    int fd = open(dev, O_RDWR);
    if (fd < 0) {
        perror(dev);
        exit(1);
    }
    if (write(fd, cmd, strlen(cmd)) != (ssize_t)strlen(cmd)) {
        perror("rpmsg write");
        exit(1);
    }
    return fd;
}

/* The reply of a command; the doorbells of a run ("k") are counted in
 * *kicks and passed over. */
static int rpmsg_reply(int fd, char *reply, size_t size, int timeout_ms, uint32_t *kicks)
{
    struct pollfd pf = { .fd = fd, .events = POLLIN };
    for (;;) {
        if (poll(&pf, 1, timeout_ms) <= 0)
            return 0;
        ssize_t r = read(fd, reply, size - 1);
        if (r <= 0)
            return 0;
        reply[r] = '\0';
        if (r == 1 && reply[0] == 'k') {
            if (kicks)
                ++*kicks;
            timeout_ms = 0;
            continue;
        }
        return 1;
    }
}

struct counts {
    FILE *out;
    unsigned long long type[FART_FE_EV_IQ + 1];
    unsigned long long events, blocks, records;
};

/* The records of a ring of the M33 (the event ring, then the up ring):
 * the events into the file, renumbered. Returns -1 for a bad record. */
static int drain(const volatile uint32_t *ring, uint32_t size, uint32_t head, uint32_t *tail,
                 uint8_t *buf, struct counts *c)
{
    uint8_t rec[FART_FE_PROTO_RECORD];
    uint32_t len;
    int rc;
    while ((rc = linht_m33_ring_read(ring, size, head, tail, rec, buf, size, &len)) == 1) {
        struct fart_fe_rec r;
        c->records++;
        if (fart_fe_proto_get(rec, &r) != 0)
            return -1;
        if (r.type == FART_FE_REC_BLOCK)
            c->blocks++;
        if (r.type > FART_FE_EV_IQ)
            continue;
        c->type[r.type]++;
        fart_fe_proto_put(&r, (uint32_t)c->events, rec);
        if (fwrite(rec, FART_FE_PROTO_RECORD, 1, c->out) != 1 ||
            (len && fwrite(buf, 1, len, c->out) != len)) {
            perror("events");
            exit(1);
        }
        c->events++;
    }
    return rc;
}

static void usage(void)
{
    fprintf(stderr, "usage: fart-m33 [-d dev] [-R rpmsg] [-p profile] [-r rate] [-D decim] "
                    "[-c 0|1] [-b block] [-C] [-W] [-L auto|tcm|ocram] [-f s32|ci16] [-k hz] "
                    "[-t s] [-o file] info|status|live|replay FRAMES|"
                    "npu-load ID:PREFIX[:NAME]...|npu-run ID [N [IN [OUT]]]\n");
    exit(2);
}

/* a whole file, with a 0 behind it */
static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n + 1u);
    if (!b || n < 0 || fread(b, 1, (size_t)n, f) != (size_t)n) {
        perror(path);
        exit(1);
    }
    fclose(f);
    b[n] = 0;
    *size = (size_t)n;
    return b;
}

/* npu-load: the networks of argv[0..n) as ID:PREFIX[:NAME] into the table,
 * with the loader of fartd (m33_npu.h) */
static int npu_load(char **arg, int n)
{
    struct linht_m33_npu_desc d[LINHT_M33_NPU_NETS];
    struct linht_m33_npu_table t;
    char err[600];
    if (n < 1 || n > (int)LINHT_M33_NPU_NETS)
        usage();
    int k, rc = 1;
    for (k = 0; k < n; k++) {
        char spec[512];
        snprintf(spec, sizeof(spec), "%s", arg[k]);
        char *prefix = strchr(spec, ':');
        if (!prefix)
            usage();
        *prefix++ = '\0';
        char *name = strchr(prefix, ':');
        if (name)
            *name++ = '\0';
        const char *base = strrchr(prefix, '/');
        if (linht_m33_npu_read(&d[k], (uint32_t)strtoul(spec, NULL, 0),
                               name ? name : base ? base + 1 : prefix, prefix, err,
                               sizeof(err)) != 0) {
            fprintf(stderr, "fart-m33: %s\n", err);
            goto out;
        }
    }
    if (linht_m33_npu_load(shm, &t, d, (unsigned)n, err, sizeof(err)) != 0) {
        fprintf(stderr, "fart-m33: %s\n", err);
        goto out;
    }
    for (int i = 0; i < n; i++) {
        const struct linht_m33_npu_net *x = &t.net[i];
        printf("npu id=%u name=%s cms=%u@0x%x flash=%u@0x%x arena=%u@0x%x fast=%u in=%u@%u "
               "out=%u@%u\n", x->id, x->name, x->cms_size, x->cms_off, x->flash_size,
               x->flash_off, x->arena_size, x->arena_off, x->fast_size, x->in.size, x->in.off,
               x->out.size, x->out.off);
    }
    printf("npu table nets=%u fast=%u@0x%x used=%u of %u\n", t.count, t.fast_size, t.fast_off,
           t.used, LINHT_M33_NPU_SIZE);
    rc = 0;
out:
    linht_m33_npu_release(d, (unsigned)k);
    return rc;
}

/* One command and its reply, printed; 0 when the reply is not an error */
static int command(const char *rdev, const char *cmd, int timeout_ms)
{
    int fd = rpmsg_open(rdev, cmd);
    char reply[512];
    int got = rpmsg_reply(fd, reply, sizeof(reply), timeout_ms, NULL);
    close(fd);
    printf("%s: %s\n", cmd, got ? reply : "(no reply)");
    return got && strncmp(reply, "error", 5) != 0 ? 0 : -1;
}

/* npu-run ID [N [IN [OUT]]] */
static int npu_run(const char *rdev, char **arg, int n)
{
    if (n < 1 || n > 4)
        usage();
    const uint32_t id = (uint32_t)strtoul(arg[0], NULL, 0);
    const unsigned runs = n > 1 ? (unsigned)strtoul(arg[1], NULL, 0) : 1u;
    struct linht_m33_npu_table t;
    get_words(&t, LINHT_M33_NPU_TABLE_OFF, sizeof(t));
    int bad;
    int e = linht_m33_npu_check(&t, W(LINHT_M33_NPU_OFF), &bad);
    int k = e ? -1 : linht_m33_npu_find(&t, id);
    if (e || k < 0) {
        fprintf(stderr, "fart-m33: no network %u in the table (%s)\n", id,
                linht_m33_npu_strerror(e));
        return 1;
    }
    const struct linht_m33_npu_net *x = &t.net[k];
    const uint32_t arena = LINHT_M33_NPU_OFF + x->arena_off;
    if (n > 2) {
        size_t size;
        uint8_t *in = read_file(arg[2], &size);
        if (size != x->in.size) {
            fprintf(stderr, "fart-m33: %s has %zu bytes, the input of network %u %u\n", arg[2],
                    size, id, x->in.size);
            return 1;
        }
        put_words(arena + x->in.off, in, size);
        __sync_synchronize();
    }
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "npu run %u %u", id, runs);
    if (command(rdev, "npu load", 2000) != 0 || command(rdev, cmd, 2000 + (int)runs) != 0)
        return 3;
    if (n > 3) {
        uint8_t *out = malloc(x->out.size + 4u);
        FILE *f = fopen(arg[3], "wb");
        if (!out || !f) {
            perror(arg[3]);
            return 1;
        }
        get_words(out, arena + x->out.off, x->out.size);
        if (fwrite(out, 1, x->out.size, f) != x->out.size || fclose(f) != 0) {
            perror(arg[3]);
            return 1;
        }
    }
    return 0;
}

static uint32_t *read_frames(const char *path, int ci16, uint64_t *nframes)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc((size_t)size + 8);
    if (!raw || fread(raw, 1, (size_t)size, f) != (size_t)size) {
        perror(path);
        exit(1);
    }
    fclose(f);
    if (!ci16) {
        *nframes = (uint64_t)size / 8u;
        return (uint32_t *)raw;
    }
    *nframes = (uint64_t)size / 4u;
    uint32_t *w = malloc(*nframes * 8u + 8u);
    if (!w) {
        perror("malloc");
        exit(1);
    }
    for (uint64_t k = 0; k < 2u * *nframes; k++) {
        int16_t v;
        memcpy(&v, raw + 2u * k, 2);
        w[k] = (uint32_t)(uint16_t)v << 16;
    }
    free(raw);
    return w;
}

static void replay_write(const uint32_t *frames, uint64_t from, uint64_t to)
{
    for (uint64_t k = from; k < to; k++) {
        uint32_t off = LINHT_M33_REPLAY_OFF + (uint32_t)(k & (LINHT_M33_REPLAY_FRAMES - 1u)) * 8u;
        *W(off) = frames[2u * k];
        *W(off + 4u) = frames[2u * k + 1u];
    }
    __sync_synchronize();
    *W(LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, replay_head)) = (uint32_t)to;
    __sync_synchronize();
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/linht-m33", *rdev = "/dev/rpmsg0", *out = "events.fev";
    unsigned profile = 1, rate = 125000, decim = 2, dc = 1, block = 256, cc = 0, cold = 0;
    unsigned ring = LINHT_M33_RING_AUTO;
    unsigned long clk = 0;
    double dur = 0;
    int o, ci16 = 0;
    while ((o = getopt(argc, argv, "d:R:p:r:D:c:b:CWL:f:k:t:o:")) != -1) {
        switch (o) {
        case 'd': dev = optarg; break;
        case 'R': rdev = optarg; break;
        case 'p': profile = (unsigned)atoi(optarg); break;
        case 'r': rate = (unsigned)atoi(optarg); break;
        case 'D': decim = (unsigned)atoi(optarg); break;
        case 'c': dc = (unsigned)atoi(optarg); break;
        case 'b': block = (unsigned)atoi(optarg); break;
        case 'C': cc = 1; break;
        case 'W': cold = 1; break;
        case 'L':
            ring = !strcmp(optarg, "auto") ? LINHT_M33_RING_AUTO :
                   !strcmp(optarg, "tcm")  ? LINHT_M33_RING_TCM :
                   !strcmp(optarg, "ocram") ? LINHT_M33_RING_OCRAM : 99u;
            if (ring == 99u)
                usage();
            break;
        case 'f':
            if (strcmp(optarg, "s32") && strcmp(optarg, "ci16"))
                usage();
            ci16 = !strcmp(optarg, "ci16");
            break;
        case 'k': clk = strtoul(optarg, NULL, 0); break;
        case 't': dur = atof(optarg); break;
        case 'o': out = optarg; break;
        default: usage();
        }
    }
    if (optind >= argc)
        usage();
    const char *cmd = argv[optind];
    const int live = !strcmp(cmd, "live"), replay = !strcmp(cmd, "replay");
    if (replay && optind + 1 >= argc)
        usage();

    if (!strcmp(cmd, "info")) {
        int fd = rpmsg_open(rdev, "info");
        char reply[512];
        if (!rpmsg_reply(fd, reply, sizeof(reply), 2000, NULL)) {
            fprintf(stderr, "fart-m33: no reply from the M33\n");
            return 1;
        }
        printf("%s\n", reply);
        return 0;
    }

    int fd = open(dev, O_RDWR | O_SYNC);
    if (fd < 0) {
        perror(dev);
        return 1;
    }
    off_t base = strcmp(dev, "/dev/mem") == 0 ? (off_t)LINHT_M33_SHM_BASE : 0;
    shm = mmap(NULL, LINHT_M33_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
    if (shm == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    if (!strcmp(cmd, "npu-load"))
        return npu_load(argv + optind + 1, argc - optind - 1);
    if (!strcmp(cmd, "npu-run"))
        return npu_run(rdev, argv + optind + 1, argc - optind - 1);

    if (!strcmp(cmd, "status")) {
        struct linht_m33_status s;
        struct linht_m33_crash c;
        if (read_status(&s) == 0 && s.magic == LINHT_M33_MAGIC)
            printf("status state=%u err=%u clk=%u frames=%llu samples=%llu records=%u "
                   "busy_pm=%llu fe_pm=%llu blk_max=%u blk_over=%u backlog_max=%u "
                   "overruns=%u fifo_err=%u tx_fifo_err=%u dma_es=%08x tx=%u tx_cut=%u "
                   "tx_late=%u tx_waits=%u up_waits=%u settings=%u blk_lag_mean=%u "
                   "blk_lag_max=%u tx_slack_min=%d tx_slack_mean=%d tx_head_lost=%u "
                   "rx_done=%llu rx_busy=%u cyc_tick=%llu cyc_intake=%llu isr_tick_max=%u "
                   "isr_intake_max=%u rx_lag_mean=%u rx_lag_max=%u tx_read_mean=%u "
                   "tx_read_max=%u rxq_max=%u rxq_drop=%u up_drop=%u tick_merged=%u "
                   "ev_waits=%u lag_blocks=%u cyc_setup=%u cyc_settings_max=%u npu_nets=%u "
                   "npu_jobs=%u npu_errors=%u npu_cyc_max=%u fe_detected=%u fe_warm=%u "
                   "fe_warm_failed=%u fe_warm_worse=%u fe_chan_new=%u fe_chan_replaced=%u "
                   "fe_chan_tagged=%u fe_chan_merged=%u src_records=%u src_lost=%u\n",
                   s.state, s.err, s.clk_hz, (unsigned long long)s.frames,
                   (unsigned long long)s.samples, s.records,
                   s.cyc_total ? (unsigned long long)((s.cyc_total - s.cyc_idle) * 1000u /
                                                      s.cyc_total) : 0ull,
                   s.cyc_total ? (unsigned long long)(s.cyc_fe * 1000u / s.cyc_total) : 0ull,
                   s.blk_max, s.blk_over, s.backlog_max, s.overruns, s.fifo_err,
                   s.tx_fifo_err, s.dma_es, s.tx_bursts, s.tx_cut, s.tx_late, s.tx_waits,
                   s.up_waits, s.settings, s.blk_lag_mean, s.blk_lag_max, s.tx_slack_min,
                   s.tx_slack_mean, s.tx_head_lost, (unsigned long long)s.rx_done, s.rx_busy,
                   (unsigned long long)s.cyc_tick, (unsigned long long)s.cyc_intake,
                   s.isr_tick_max, s.isr_intake_max, s.rx_lag_mean, s.rx_lag_max,
                   s.tx_read_mean, s.tx_read_max, s.rxq_max, s.rxq_drop, s.up_drop,
                   s.tick_merged, s.ev_waits, s.lag_blocks, s.cyc_setup, s.cyc_settings_max,
                   s.npu_nets, s.npu_jobs, s.npu_errors, s.npu_cyc_max, s.fe_detected,
                   s.fe_warm, s.fe_warm_failed, s.fe_warm_worse, s.fe_chan_new,
                   s.fe_chan_replaced, s.fe_chan_tagged, s.fe_chan_merged, s.src_records,
                   s.src_lost);
        else
            printf("status none\n");
        get_words(&c, LINHT_M33_CRASH_OFF, sizeof(c));
        if (c.magic == LINHT_M33_MAGIC)
            printf("crash cfsr=%08x hfsr=%08x bfar=%08x mmfar=%08x pc=%08x lr=%08x psr=%08x "
                   "sp=%08x\n", c.cfsr, c.hfsr, c.bfar, c.mmfar, c.pc, c.lr, c.psr, c.sp);
        return 0;
    }
    if ((!live && !replay) || !rate || !decim || rate % decim)
        usage();

    uint32_t *frames = NULL;
    uint64_t nframes = 0, head = 0;
    if (replay) {
        frames = read_frames(argv[optind + 1], ci16, &nframes);
        if (!dur)
            dur = (double)nframes / rate + 5.0;
    } else if (!dur) {
        dur = 10.0;
    }

    struct linht_m33_ctrl ctl;
    memset(&ctl, 0, sizeof(ctl));
    ctl.magic = LINHT_M33_MAGIC;
    ctl.version = LINHT_M33_VERSION;
    ctl.rate = rate;
    ctl.dc_corner_hz = dc ? 10.0f : -1.0f;
    ctl.ring = ring;
    ctl.clk_expect = (uint32_t)clk;
    ctl.duration_ms = (uint32_t)(dur * 1000.0);
    ctl.replay_total = (uint32_t)nframes;
    put_words(LINHT_M33_CTRL_OFF, &ctl, sizeof(ctl));

    /* the settings: the first record of the down ring */
    struct fart_fe_rec sr;
    uint8_t srec[FART_FE_PROTO_RECORD];
    uint32_t dn_head = 0;
    memset(&sr, 0, sizeof(sr));
    sr.type = FART_FE_REC_SETTINGS;
    sr.u.settings.profile = profile;
    sr.u.settings.fe_block = block;
    sr.u.settings.sample_rate = rate / decim;
    sr.u.settings.block_len = 64;
    sr.u.settings.carrier_cancel = (uint8_t)cc;
    sr.u.settings.flags = cold ? FART_FE_SET_COLD : 0;
    fart_fe_proto_put(&sr, 0, srec);
    linht_m33_ring_write(W(LINHT_M33_DN_OFF), LINHT_M33_DN_SIZE, &dn_head, 0, srec, NULL, 0);
    __sync_synchronize();
    *W(LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, dn_head)) = dn_head;
    /* The status of the last run away, so that its frame count does not
     * let the replay below run ahead of the M33. */
    for (uint32_t i = 0; i < sizeof(struct linht_m33_status); i += 4u)
        *W(LINHT_M33_STATUS_OFF + i) = 0;
    *W(LINHT_M33_CRASH_OFF) = 0;
    __sync_synchronize();

    /* The replay stays this many frames ahead of the M33 */
    const uint64_t lead = LINHT_M33_REPLAY_FRAMES - 16384u;
    if (replay) {
        head = nframes < lead ? nframes : lead;
        replay_write(frames, 0, head);
    }

    struct counts cnt;
    memset(&cnt, 0, sizeof(cnt));
    cnt.out = fopen(out, "wb");
    uint8_t *buf = malloc(LINHT_M33_UP_SIZE);
    if (!cnt.out || !buf) {
        perror(out);
        return 1;
    }
    int rfd = rpmsg_open(rdev, live ? "live" : "replay");
    const volatile uint32_t *up_ring = W(LINHT_M33_UP_OFF), *ev_ring = W(LINHT_M33_EV_OFF);
    uint32_t kicks = 0;
    double t0 = now_s(), t_next = t0 + 1.0;
    uint32_t tail = 0, ev_tail = 0;
    int bad = 0, stopped = 0, got = 0;
    char reply[512];
    for (;;) {
        got = rpmsg_reply(rfd, reply, sizeof(reply), 10, &kicks);
        *W(LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, kicks_seen)) = kicks;
        double t = now_s();
        struct linht_m33_status s;
        int have = read_status(&s) == 0 && s.magic == LINHT_M33_MAGIC;
        if (replay && have && head < nframes) {
            uint64_t lim = s.frames + lead < nframes ? s.frames + lead : nframes;
            if (lim > head) {
                replay_write(frames, head, lim);
                head = lim;
            }
        }
        if (have && !bad) {
            uint32_t ev_head = *W(LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status,
                                                                 ev_head));
            uint32_t up_head = *W(LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status,
                                                                 up_head));
            if (drain(ev_ring, LINHT_M33_EV_SIZE, ev_head, &ev_tail, buf, &cnt) < 0 ||
                drain(up_ring, LINHT_M33_UP_SIZE, up_head, &tail, buf, &cnt) < 0)
                bad = 1;
            *W(LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, ev_tail)) = ev_tail;
            *W(LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, up_tail)) = tail;
            __sync_synchronize();
        }
        if (have && t >= t_next) {
            printf("t=%.0f state=%u frames=%llu events=%llu blocks=%llu\n", t - t0, s.state,
                   (unsigned long long)s.frames, cnt.events, cnt.blocks);
            fflush(stdout);
            t_next += 1.0;
        }
        if (got)
            break;
        if (!stopped && t - t0 >= dur + 2.0) {
            *W(LINHT_M33_CTRL_OFF + offsetof(struct linht_m33_ctrl, stop)) = 1;
            __sync_synchronize();
            stopped = 1;
        }
        if (stopped && t - t0 > dur + 10.0)
            break;
    }
    struct linht_m33_status s;
    if (read_status(&s) == 0 && !bad &&
        (drain(ev_ring, LINHT_M33_EV_SIZE,
               *W(LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status, ev_head)), &ev_tail,
               buf, &cnt) < 0 ||
         drain(up_ring, LINHT_M33_UP_SIZE,
               *W(LINHT_M33_STATUS_OFF + offsetof(struct linht_m33_status, up_head)), &tail,
               buf, &cnt) < 0))
        bad = 1;
    fclose(cnt.out);
    close(rfd);

    printf("reply: %s\n", got ? reply : "(none)");
    printf("records %llu of %u, blocks %llu, events %llu: sync %llu header %llu soft %llu "
           "end %llu drop %llu iq %llu%s\n",
           cnt.records, s.records, cnt.blocks, cnt.events, cnt.type[FART_FE_EV_SYNC],
           cnt.type[FART_FE_EV_HEADER],
           cnt.type[FART_FE_EV_SOFT], cnt.type[FART_FE_EV_END], cnt.type[FART_FE_EV_DROP],
           cnt.type[FART_FE_EV_IQ], bad ? ", bad record" : "");
    struct linht_m33_crash c;
    get_words(&c, LINHT_M33_CRASH_OFF, sizeof(c));
    if (c.magic == LINHT_M33_MAGIC)
        printf("crash cfsr=%08x hfsr=%08x bfar=%08x pc=%08x lr=%08x\n", c.cfsr, c.hfsr, c.bfar,
               c.pc, c.lr);
    return got && !bad && s.state == LINHT_M33_DONE && cnt.records == s.records ? 0 : 3;
}
