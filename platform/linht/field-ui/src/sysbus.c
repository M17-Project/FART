/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sysbus.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <stdlib.h>

/*
 * Development: FART_FIELD_UI_FAKE_BUS=FILE stands in for the bus (host
 * screenshots). One property per line: "charger|gnss NAME TYPE VALUE",
 * for example "charger BatteryVoltage d 7.86" or "gnss Fix s 3D".
 */
static int fake_props(enum fu_service s, struct fu_prop *p, int max)
{
    const char *path = getenv("FART_FIELD_UI_FAKE_BUS");
    char line[128], svc[16], name[32], type[4], val[32];
    FILE *f;
    int n = 0;

    if (!path || !(f = fopen(path, "r")))
        return -2;
    while (fgets(line, sizeof(line), f) && n < max)
        if (sscanf(line, "%15s %31s %3s %31s", svc, name, type, val) == 4 &&
            !strcmp(svc, s == FU_SVC_CHARGER ? "charger" : "gnss")) {
            memset(&p[n], 0, sizeof(p[n]));
            snprintf(p[n].name, sizeof(p[n].name), "%s", name);
            p[n].type = type[0];
            if (type[0] == 's')
                snprintf(p[n].s, sizeof(p[n].s), "%s", val);
            else
                p[n].d = atof(val);
            n++;
        }
    fclose(f);
    return n ? n : -1;
}

#ifdef FU_HAVE_SDBUS
#include <systemd/sd-bus.h>

static sd_bus *bus;
static sd_bus_slot *slot;
static bool changed;

static const struct {
    const char *name, *path;
} svc[] = {
    [FU_SVC_CHARGER] = { "org.m17project.linht.Charger1",
                         "/org/m17project/linht/Charger1" },
    [FU_SVC_GNSS] = { "org.m17project.linht.Gnss1",
                      "/org/m17project/linht/Gnss1" },
};

static int on_changed(sd_bus_message *m, void *u, sd_bus_error *e)
{
    (void)m; (void)u; (void)e;
    changed = true;
    return 0;
}

int fu_bus_open(void)
{
    if (bus)
        return 0;
    if (sd_bus_open_system(&bus) < 0) {
        bus = NULL;
        return -1;
    }
    /* Gnss1 sends PropertiesChanged for Fix, Valid, Health ...; Charger1
     * sends none: it is read every poll. */
    sd_bus_match_signal(bus, &slot, svc[FU_SVC_GNSS].name,
                        svc[FU_SVC_GNSS].path,
                        "org.freedesktop.DBus.Properties",
                        "PropertiesChanged", on_changed, NULL);
    return 0;
}

void fu_bus_close(void)
{
    slot = sd_bus_slot_unref(slot);
    bus = sd_bus_flush_close_unref(bus);
}

int fu_bus_fd(void)
{
    return bus ? sd_bus_get_fd(bus) : -1;
}

bool fu_bus_process(void)
{
    if (!bus)
        return false;
    changed = false;
    while (sd_bus_process(bus, NULL) > 0)
        ;
    return changed;
}

/* One value of a variant into p; false for types that are skipped. */
static bool read_variant(sd_bus_message *m, struct fu_prop *p)
{
    char type;
    const char *contents;

    if (sd_bus_message_peek_type(m, &type, &contents) < 0 || !contents)
        return false;
    p->type = contents[0];
    if (sd_bus_message_enter_container(m, 'v', contents) < 0)
        return false;
    switch (contents[0]) {
    case 'd': sd_bus_message_read_basic(m, 'd', &p->d); break;
    case 'b': { int b = 0; sd_bus_message_read_basic(m, 'b', &b); p->d = b; break; }
    case 'u': { uint32_t v = 0; sd_bus_message_read_basic(m, 'u', &v); p->d = v; break; }
    case 'i': { int32_t v = 0; sd_bus_message_read_basic(m, 'i', &v); p->d = v; break; }
    case 't': { uint64_t v = 0; sd_bus_message_read_basic(m, 't', &v); p->d = (double)v; break; }
    case 'x': { int64_t v = 0; sd_bus_message_read_basic(m, 'x', &v); p->d = (double)v; break; }
    case 'n': { int16_t v = 0; sd_bus_message_read_basic(m, 'n', &v); p->d = v; break; }
    case 'q': { uint16_t v = 0; sd_bus_message_read_basic(m, 'q', &v); p->d = v; break; }
    case 's': {
        const char *s = "";
        sd_bus_message_read_basic(m, 's', &s);
        snprintf(p->s, sizeof(p->s), "%s", s);
        break;
    }
    default:
        sd_bus_message_skip(m, contents);
        sd_bus_message_exit_container(m);
        return false;
    }
    sd_bus_message_exit_container(m);
    return true;
}

int fu_bus_props(enum fu_service s, struct fu_prop *p, int max)
{
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int n = fake_props(s, p, max);

    if (n != -2)
        return n;
    n = 0;
    if (!bus)
        return -1;
    if (sd_bus_call_method(bus, svc[s].name, svc[s].path,
                           "org.freedesktop.DBus.Properties", "GetAll", &err,
                           &reply, "s", svc[s].name) < 0) {
        sd_bus_error_free(&err);
        return -1;
    }
    if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
            const char *name = "";

            sd_bus_message_read_basic(reply, 's', &name);
            if (n < max) {
                memset(&p[n], 0, sizeof(p[n]));
                snprintf(p[n].name, sizeof(p[n].name), "%s", name);
                if (read_variant(reply, &p[n]))
                    n++;
            } else {
                sd_bus_message_skip(reply, "v");
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    return n;
}

int fu_bus_quiet(unsigned seconds, char *err, size_t len)
{
    sd_bus_message *reply = NULL;
    sd_bus_error e = SD_BUS_ERROR_NULL;
    uint32_t granted = 0;
    int r;

    if (!bus) {
        snprintf(err, len, "no bus");
        return -1;
    }
    r = sd_bus_call_method(bus, svc[FU_SVC_CHARGER].name,
                           svc[FU_SVC_CHARGER].path,
                           svc[FU_SVC_CHARGER].name, "Quiet", &e, &reply,
                           "u", (uint32_t)seconds);
    if (r < 0) {
        const char *n = e.name ? strrchr(e.name, '.') : NULL;

        snprintf(err, len, "%s", n ? n + 1 : "no daemon");
        sd_bus_error_free(&e);
        return -1;
    }
    sd_bus_message_read(reply, "u", &granted);
    sd_bus_message_unref(reply);
    return (int)granted;
}

#else

int fu_bus_quiet(unsigned seconds, char *err, size_t len)
{
    (void)seconds;
    snprintf(err, len, "no bus");
    return -1;
}

int fu_bus_open(void) { return -1; }
void fu_bus_close(void) {}
int fu_bus_fd(void) { return -1; }
bool fu_bus_process(void) { return false; }
int fu_bus_props(enum fu_service s, struct fu_prop *p, int max)
{
    int n = fake_props(s, p, max);

    return n == -2 ? -1 : n;
}

#endif
