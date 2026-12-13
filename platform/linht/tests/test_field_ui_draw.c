/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fu_ui_draw() draws a frame only when it differs from the one on the
 * screen: values that the screen does not show, or shows at a coarser
 * resolution, cause no redraw. Built with the screen recorder in place
 * of raylib (field-ui/dev/rec).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "fieldlog.h"
#include "model.h"
#include "ui.h"

static int fails;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
    fails++; } } while (0)

static const char *const palette[] = {
    "000000", "001e5a", "0046aa", "50e6ff", "3cff3c", "ffc800", "ff3c32",
    "ffffff", "b4b4b4",
};

static char frame[1 << 17];

/* Draw the frame of v and read it into frame. */
static void frame_read(const struct fu_view *v)
{
    const char *path = "test_field_ui_draw_role.json";
    FILE *fp;
    size_t n;

    CHECK(fu_ui_draw(v, path));
    fp = fopen(path, "r");
    CHECK(fp != NULL);
    n = fp ? fread(frame, 1, sizeof(frame) - 1, fp) : 0;
    if (fp)
        fclose(fp);
    frame[n] = '\0';
    remove(path);
}

/* True if the frame of v has no text op with exactly this text. */
static bool frame_lacks(const struct fu_view *v, const char *text)
{
    char t[64];

    frame_read(v);
    snprintf(t, sizeof(t), "\"text\": \"%s\"", text);
    return strstr(frame, t) == NULL;
}

/*
 * The frame of v as the recorder keeps it: every colour is one of the
 * palette, and each text of want (NULL-terminated) is drawn, at least
 * once in its colour when it has "TEXT|RRGGBB".
 */
static void frame_has(const struct fu_view *v, const char *const *want)
{
    frame_read(v);
    for (const char *p = strstr(frame, "\"color\": \""); p;
         p = strstr(p + 1, "\"color\": \"")) {
        bool ok = false;

        for (size_t k = 0; k < sizeof(palette) / sizeof(palette[0]); k++)
            ok = ok || !strncmp(p + 10, palette[k], 6);
        if (!ok)
            fprintf(stderr, "colour %.6s is not in the palette\n", p + 10);
        CHECK(ok);
    }
    for (; *want; want++) {
        char t[64], c[8] = "";
        const char *bar = strchr(*want, '|');
        bool found = false;

        snprintf(t, sizeof(t), "\"text\": \"%.*s\"",
                 bar ? (int)(bar - *want) : (int)strlen(*want), *want);
        if (bar)
            snprintf(c, sizeof(c), "%s", bar + 1);
        for (const char *p = strstr(frame, t); p && !found; p = strstr(p + 1, t)) {
            /* the colour comes before the text in the same op */
            const char *op = p, *q;

            while (op > frame && *op != '{')
                op--;
            q = strstr(op, "\"color\": \"");
            found = !c[0] || (q && q < p && !strncmp(q + 10, c, 6));
        }
        if (!found)
            fprintf(stderr, "no text %s\n", *want);
        CHECK(found);
    }
}

/* The roles: STA line 6 of a client and a hotspot, the sections of HEAR. */
static void roles(void)
{
    static struct fu_station st;
    static struct fu_app a;
    static struct fu_field f;
    static struct fu_cpu cpu;
    struct fu_view v = {
        .app = &a, .st = &st, .field = &f, .fartd_ok = true, .now = 100,
        .log_where = "", .cpu = &cpu, .version = "",
    };

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.callsign=N0CALL-C\nstatus.role=client\n"
        "status.neighbours=2\n"
        "neighbour addr=0x7d01 callsign=N0HOST ipv4=- rssi_dbfs=-61 "
        "snr_db=19.5 last_heard_s=2.0 role=hotspot partner=1\n"
        "neighbour addr=0x00b1 callsign=N0CALL-B ipv4=- rssi_dbfs=-58 "
        "snr_db=21.0 last_heard_s=1.0 role=peer partner=0\n"
        "assoc.role=client\nassoc.state=scan\nassoc.hotspot=0x0000\n"
        "assoc.network_want=FART-NET\nassoc.reject_reason=unknown-key\n"
        "network addr=0x7d01 callsign=N0HOST name=FART-NET closed=1 uplink=1 "
        "auth=verified key_state=verified key_hotspot=1 snr_db=19.5 age_s=2.0 "
        "selected=1\n"
        "network addr=0x6c22 callsign=N0CALL-7 name=OPEN-NET closed=1 uplink=0 "
        "auth=unsigned key_state=- key_hotspot=0 snr_db=8.5 age_s=3.0 "
        "selected=0\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    a.screen = FS_STATUS;
    /* the link off: the network it wants, grey */
    frame_has(&v, (const char *[]){ "CLIENT FART-NET|b4b4b4", NULL });
    fu_link_set(&a.link, true, 100);
    frame_has(&v, (const char *[]){ "scan  2 nets|ffc800", "SEARCHING", NULL });
    snprintf(st.assoc.state, sizeof(st.assoc.state), "rejected");
    frame_has(&v, (const char *[]){ "refused: unknown key|ff3c32", NULL });
    snprintf(st.assoc.state, sizeof(st.assoc.state), "joining");
    snprintf(st.assoc.hotspot_callsign, sizeof(st.assoc.hotspot_callsign),
             "N0HOST");
    frame_has(&v, (const char *[]){ "joining N0HOST", NULL });
    snprintf(st.assoc.state, sizeof(st.assoc.state), "associated");
    st.assoc.hotspot = 0x7d01;
    fu_app_refresh(&a, &st);
    frame_has(&v, (const char *[]){ "N0HOST -61dBFS 20dB", NULL });
    /* HEAR: the networks (the chosen one marked, the closed one without a
     * verified key with an amber !), then the others in grey */
    a.screen = FS_HEAR;
    frame_has(&v, (const char *[]){ "*FART-NET|ffffff", "U|3cff3c", "+|3cff3c",
                                    " OPEN-NET", "!|ffc800",
                                    "P N0CALL-B       21dB|b4b4b4", NULL });

    /* a hotspot */
    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.callsign=N0CALL-H\nstatus.role=hotspot\n"
        "status.uplink=up\nstatus.neighbours=1\n"
        "neighbour addr=0x5a1e callsign=N0CALL-B ipv4=- rssi_dbfs=-58 "
        "snr_db=21.0 last_heard_s=1.0 role=client partner=1\n"
        "assoc.role=hotspot\nassoc.clients=2\n"
        "client addr=0x5a1e callsign=N0CALL-B auth=verified active=1 present=1 "
        "lease_left_s=412.0 ipv4=10.73.0.12/24\n"
        "client addr=0x4c04 callsign=N0CALL-4 auth=verified active=1 present=0 "
        "lease_left_s=300.0 ipv4=10.73.0.14/24\n"
        "wake.clients_present=0\nuplink.interface=usb0\nuplink.state=up\n");
    fu_model_parse_keys(&st, "ok\nstranger addr=0x0e3a callsign=N0CALL-1 "
        "why=unknown-key fp=6FQT-W2MB-9XJR-D4KE passes=0 joined=1 "
        "snr_db=18.0\n");
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    a.screen = FS_STATUS;
    frame_has(&v, (const char *[]){ "HOTSPOT N0CALL-H closed|b4b4b4", NULL });
    fu_link_set(&a.link, true, 100);
    fu_link_update_role(&a.link, a.role, &st, NULL, 100);
    /* READY in a cyan frame, no client and the uplink */
    frame_has(&v, (const char *[]){ "READY|50e6ff", "no client  ",
                                    "UP usb0|3cff3c", NULL });
    st.wake_clients_present = 3;
    snprintf(st.uplink, sizeof(st.uplink), "failed");
    fu_link_update_role(&a.link, a.role, &st, NULL, 101);
    frame_has(&v, (const char *[]){ "ACTIVE", "3 clients  |3cff3c",
                                    "failed|ff3c32", NULL });
    /* HEAR: the clients (the one away in grey), the station that wants to
     * join */
    a.screen = FS_HEAR;
    frame_has(&v, (const char *[]){ "*N0CALL-B|ffffff", ".12|50e6ff",
                                    "412s|50e6ff", " N0CALL-4|b4b4b4",
                                    "300s|b4b4b4", "JOIN?|ffc800",
                                    "N0CALL-1|ffffff", NULL });
    /* STA, the network page */
    a.screen = FS_STATUS;
    a.sta_page = SP_NET;
    frame_has(&v, (const char *[]){ "NETWORK", "usb0 -- failed", NULL });
}

/* The profile line of STA and the PEER view: one fixed profile, and the
 * rate selection of fartd with the profiles in use with the link peer. */
static void profiles(void)
{
    static struct fu_station st;
    static struct fu_app a;
    static struct fu_field f;
    static struct fu_cpu cpu;
    struct fu_view v = {
        .app = &a, .st = &st, .field = &f, .fartd_ok = true, .now = 100,
        .log_where = "", .cpu = &cpu, .version = "",
    };
#define NB(tx, rx) "neighbour addr=0x00b1 callsign=N0CALL-B ipv4=- " \
        "rssi_dbfs=-58 snr_db=30.0 last_heard_s=1.0 profile=7 " \
        "tx_profile=" #tx " rx_profile=" #rx " role=peer partner=1\n"

    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.callsign=N0CALL-C\nstatus.role=peer\n"
        "status.phy_profile=7\nstatus.phy_name=qpsk-110k-r12\n"
        "status.backend=linht-hwd\nstatus.neighbours=1\n" NB(0, 12));
    st.valid = true;
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    a.screen = FS_STATUS;
    /* one fixed profile: its number and name; what the other
     * station chose for us is not shown */
    frame_has(&v, (const char *[]){ "P7|ffffff", "qpsk-110k-r12|50e6ff",
                                    "hwd|b4b4b4", NULL });
    CHECK(frame_lacks(&v, "AUTO") && frame_lacks(&v, "P12"));
    a.screen = FS_PEER;
    a.target = st.nb[0];
    a.target_kind = HI_PEER;
    fu_app_refresh(&a, &st);
    CHECK(frame_lacks(&v, "P12") && frame_lacks(&v, "RX"));

    /* the rate selection runs, no DATA frame yet: the profiles it
     * chooses from */
    fu_model_parse(&st, "ok\nstatus.neighbours=1\n" NB(0, 0)
        "mac.rate=snr-v\nmac.rate_profile_lo=7\nmac.rate_profile_hi=13\n");
    fu_app_refresh(&a, &st);
    a.screen = FS_STATUS;
    frame_has(&v, (const char *[]){ "AUTO|ffffff", "P7-13|50e6ff",
                                    "hwd|b4b4b4", NULL });
    CHECK(frame_lacks(&v, "qpsk-110k-r12") && frame_lacks(&v, "P7"));
    a.screen = FS_PEER;
    CHECK(frame_lacks(&v, "TX") && frame_lacks(&v, "RX"));

    /* our DATA frames on profile 13, no DATA frame of the peer yet */
    fu_model_parse(&st, "ok\nstatus.neighbours=1\n" NB(13, 0));
    fu_app_refresh(&a, &st);
    a.screen = FS_STATUS;
    frame_has(&v, (const char *[]){ "AUTO|ffffff", "TX|b4b4b4", "P13|50e6ff",
                                    "RX|b4b4b4", "--|b4b4b4", NULL });
    CHECK(frame_lacks(&v, "P7-13"));

    /* both directions, each with its own profile */
    fu_model_parse(&st, "ok\nstatus.neighbours=1\n" NB(13, 12));
    fu_app_refresh(&a, &st);
    frame_has(&v, (const char *[]){ "AUTO|ffffff", "TX|b4b4b4", "P13|50e6ff",
                                    "RX|b4b4b4", "P12|50e6ff", "hwd|b4b4b4",
                                    NULL });
    a.screen = FS_PEER;
    frame_has(&v, (const char *[]){ "N0CALL-B PEER", "TX|b4b4b4",
                                    "P13|50e6ff", "RX|b4b4b4", "P12|50e6ff",
                                    NULL });
    /* a station that is not heard any more: grey */
    fu_model_parse(&st, "ok\nstatus.neighbours=1\n"
        "neighbour addr=0x00b1 callsign=N0CALL-B ipv4=- rssi_dbfs=-58 "
        "snr_db=30.0 last_heard_s=9.0 tx_profile=13 rx_profile=12 "
        "role=peer partner=1\n");
    fu_app_refresh(&a, &st);
    frame_has(&v, (const char *[]){ "P13|b4b4b4", "P12|b4b4b4", NULL });

    /* the peer left the table: the range again */
    fu_model_parse(&st, "ok\nstatus.neighbours=0\n");
    fu_app_refresh(&a, &st);
    a.screen = FS_STATUS;
    frame_has(&v, (const char *[]){ "AUTO|ffffff", "P7-13|50e6ff", NULL });
#undef NB
}

/* The question of Replace key, for a station with a new key: the new
 * fingerprint, what happens to the old key in red, and the hint of the
 * keys. The question of Confirm key does not speak of an old key. */
static void key_replace(void)
{
    static struct fu_station st;
    static struct fu_app a;
    static struct fu_field f;
    static struct fu_cpu cpu;
    struct fu_view v = {
        .app = &a, .st = &st, .field = &f, .fartd_ok = true, .now = 100,
        .log_where = "", .cpu = &cpu, .version = "",
    };

    fu_model_init(&st);
    st.valid = true;
    fu_app_init(&a);
    a.target.addr = 0xc2;
    a.target.key_changed = true;
    snprintf(a.target.callsign, sizeof(a.target.callsign), "N0CALL-9");
    snprintf(a.target.fp, sizeof(a.target.fp), "R2D2-C3P0-XY12-ZZ34");
    a.screen = FS_CONFIRM;
    a.confirm_back = FS_PEER;
    a.confirm_for = CF_KEY_REPLACE;
    frame_has(&v, (const char *[]){ "N0CALL-9", "R2D2 C3P0", "XY12 ZZ34",
                                    "NEW KEY, OLD ONE DENIED|ff3c32",
                                    "Same on the other unit?",
                                    "ENT replace  ESC cancel", NULL });
    CHECK(frame_lacks(&v, "TRUST AS HOTSPOT?"));
    snprintf(a.target.role, sizeof(a.target.role), "hotspot");
    frame_has(&v, (const char *[]){ "NEW KEY, OLD ONE DENIED|ff3c32",
                                    "TRUST AS HOTSPOT?|ffc800", NULL });
    a.target.key_changed = false;
    a.confirm_for = CF_KEY_TRUST;
    frame_has(&v, (const char *[]){ "Same on the other unit?",
                                    "ENT confirm  ESC cancel", NULL });
    CHECK(frame_lacks(&v, "NEW KEY, OLD ONE DENIED"));
}

int main(void)
{
    static struct fu_station st;
    static struct fu_app a;
    static struct fu_field f;
    static struct fu_cpu cpu;
    struct fu_view v = {
        .app = &a, .st = &st, .field = &f, .fartd_ok = true, .now = 100,
        .log_where = "", .cpu = &cpu, .version = "",
    };

    fu_ui_init();
    fu_model_init(&st);
    fu_model_parse(&st, "ok\nstatus.callsign=N5CALL-C\nstatus.neighbours=1\n"
        "neighbour addr=0x5a1e callsign=N5CALL-B ipv4=10.73.0.2/24 "
        "rssi_dbfs=-80 snr_db=12.0 last_heard_s=3.0 partner=1\n");
    fu_app_init(&a);
    fu_app_refresh(&a, &st);
    /* HEAR has no clock, so the test does not depend on the minute */
    a.screen = FS_HEAR;

    CHECK(fu_ui_draw(&v, NULL));
    CHECK(!fu_ui_draw(&v, NULL));
    /* counters of fartd that HEAR does not show */
    st.load.blocks += 977;
    st.phy.detected++;
    st.mac.rx_mpdu += 5;
    st.time_s += 1.0;
    CHECK(!fu_ui_draw(&v, NULL));
    /* the age is shown in whole seconds */
    st.nb[0].last_heard_s = 3.2;
    CHECK(!fu_ui_draw(&v, NULL));
    st.nb[0].last_heard_s = 4.0;
    CHECK(fu_ui_draw(&v, NULL));
    CHECK(!fu_ui_draw(&v, NULL));
    /* a shown value */
    st.nb[0].rssi_db = -70;
    CHECK(fu_ui_draw(&v, NULL));
    /* the side menu over the screen: opening and closing it changes
     * the frame, and so does the padlock of the key lock */
    a.menu = true;
    CHECK(fu_ui_draw(&v, NULL));
    CHECK(!fu_ui_draw(&v, NULL));
    /* the state in a cell (key 9, the volume) and the lock in its title */
    a.uc.volume = 25;
    CHECK(fu_ui_draw(&v, NULL));
    CHECK(!fu_ui_draw(&v, NULL));
    a.keylock = true;
    CHECK(fu_ui_draw(&v, NULL));
    a.keylock = false;
    CHECK(fu_ui_draw(&v, NULL));
    a.menu = false;
    CHECK(fu_ui_draw(&v, NULL));
    a.keylock = true;
    CHECK(fu_ui_draw(&v, NULL));
    a.keylock = false;
    CHECK(fu_ui_draw(&v, NULL));
    /* the information page under STA (no clock source in the field
     * status, so no age that follows the time) */
    a.screen = FS_STATUS;
    a.sta_page = SP_INFO;
    CHECK(fu_ui_draw(&v, NULL));
    CHECK(!fu_ui_draw(&v, NULL));
    v.version = "20261126-1234567";
    CHECK(fu_ui_draw(&v, NULL));
    st.load.blocks += 977;
    CHECK(!fu_ui_draw(&v, NULL));
    a.sta_page = SP_STATUS;
    /* another screen */
    a.screen = FS_SET;
    CHECK(fu_ui_draw(&v, NULL));
    CHECK(!fu_ui_draw(&v, NULL));
    /* the waterfall: a new row redraws, the same rows do not; the frame
     * has the bitmap with the level colours of the palette only */
    {
        static struct fu_spec_row r;
        static char shot[1 << 16];
        static const char *const pal[] = {
            "000000", "001e5a", "0046aa", "50e6ff", "3cff3c", "ffc800",
            "ff3c32", "ffffff", "b4b4b4",
        };
        FILE *fp;
        size_t n;
        char *p;

        a.screen = FS_WATERFALL;
        fu_wfa_open(&a.wf, 437e6, false, 0.0);
        CHECK(fu_ui_draw(&v, NULL));        /* waiting for the spectrum */
        CHECK(!fu_ui_draw(&v, NULL));
        a.wf.pic.bin_hz = 244.140625;
        a.wf.pic.center_hz = 437e6;
        memset(r.max, 46, sizeof(r.max));
        memset(r.avg, 46, sizeof(r.avg));
        r.max[150] = 130;
        r.n = 61;
        r.center_hz = 437e6;
        fu_wf_add(&a.wf.pic, &r, false);
        CHECK(fu_ui_draw(&v, NULL));
        CHECK(!fu_ui_draw(&v, NULL));
        fu_wf_add(&a.wf.pic, &r, false);
        CHECK(fu_ui_draw(&v, NULL));
        CHECK(!fu_ui_draw(&v, NULL));
        /* tuned: the frequency in amber */
        a.wf.hz = 437.025e6;
        CHECK(fu_ui_draw(&v, NULL));
        CHECK(fu_ui_draw(&v, "test_field_ui_draw_wf.json"));
        fp = fopen("test_field_ui_draw_wf.json", "r");
        CHECK(fp != NULL);
        n = fp ? fread(shot, 1, sizeof(shot) - 1, fp) : 0;
        if (fp)
            fclose(fp);
        shot[n] = '\0';
        CHECK(strstr(shot, "\"op\": \"image\", \"x\": 0, \"y\": 29, "
                     "\"w\": 160, \"h\": 81") != NULL);
        CHECK(strstr(shot, "437.0250 MHz") && strstr(shot, "pk -62dB"));
        /* every colour of the frame is one of the palette */
        for (p = strstr(shot, "\"palette\": ["); p && *p != ']'; p++) {
            if (*p == '"' && strlen(p) > 7 && p[7] == '"') {
                bool ok = false;

                for (size_t k = 0; k < sizeof(pal) / sizeof(pal[0]); k++)
                    ok = ok || !strncmp(p + 1, pal[k], 6);
                CHECK(ok);
                p += 7;
            }
        }
        remove("test_field_ui_draw_wf.json");
        fu_wfa_close(&a.wf);
        a.screen = FS_SET;
        CHECK(fu_ui_draw(&v, NULL));
    }
    /* a screenshot always draws, and the frame stays the one shown */
    CHECK(fu_ui_draw(&v, "test_field_ui_draw.json"));
    CHECK(!fu_ui_draw(&v, NULL));
    remove("test_field_ui_draw.json");
    roles();
    profiles();
    key_replace();
    fu_ui_close();

    if (fails)
        fprintf(stderr, "%d check(s) failed\n", fails);
    return fails != 0;
}
