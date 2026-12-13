/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Test of the radio control (fart/radio.h): the helper process of
 * fart_radio_ctl_cmd_open() with a shell script as the helper, and the
 * requests through the table of the control object.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "fart/radio.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* A helper that switches nothing: "tx" and "rx" are ok, "status" answers
 * with text, "busy" as in transmit state, anything else is unknown. */
#define HELPER \
    "echo ready; while read l; do case $l in " \
    "tx|rx) echo ok;; " \
    "status) echo ok pa=0 mix=-6.0 dac=-3;; " \
    "busy) echo err in transmit state;; " \
    "*) echo err unknown request;; esac; done"

static void test_helper(void)
{
    fart_radio_ctl_t *c = fart_radio_ctl_cmd_open(HELPER, 2000);
    char reply[64];

    CHECK(c != NULL);
    if (!c)
        return;
    CHECK(c->ops->set_tx(c, true) == 0);
    CHECK(c->ops->set_tx(c, false) == 0);
    CHECK(fart_radio_ctl_request(c, "rx", NULL, 0) == 0);
    CHECK(fart_radio_ctl_request(c, "status", reply, sizeof(reply)) == 0 &&
          !strcmp(reply, "pa=0 mix=-6.0 dac=-3"));
    CHECK(fart_radio_ctl_request(c, "tx", reply, sizeof(reply)) == 0 &&
          reply[0] == '\0');
    CHECK(fart_radio_ctl_request(c, "mute", reply, sizeof(reply)) != 0 &&
          errno == EIO && !strcmp(reply, "unknown request"));
    CHECK(fart_radio_ctl_request(c, "busy", reply, sizeof(reply)) != 0 &&
          errno == EBUSY && !strcmp(reply, "in transmit state"));
    CHECK(fart_radio_ctl_request(c, "mute", NULL, 0) != 0 && errno == EIO);
    c->ops->close(c);
}

static void test_open_errors(void)
{
    CHECK(fart_radio_ctl_cmd_open("echo hello", 2000) == NULL &&
          errno == EPROTO);
    CHECK(fart_radio_ctl_cmd_open("exit 3", 2000) == NULL && errno == EPIPE);
    CHECK(fart_radio_ctl_cmd_open("exec sleep 5", 200) == NULL &&
          errno == ETIMEDOUT);
    CHECK(fart_radio_ctl_cmd_open("", 200) == NULL && errno == EINVAL);
}

/* A control object of its own, without requests. */
static int bare_set_tx(fart_radio_ctl_t *c, bool tx) { return 0; }
static void bare_close(fart_radio_ctl_t *c) { }

static void test_no_requests(void)
{
    static const struct fart_radio_ctl_ops ops = {
        .set_tx = bare_set_tx, .close = bare_close,
    };
    struct fart_radio_ctl bare = { .ops = &ops };
    char reply[16] = "x";

    CHECK(fart_radio_ctl_request(&bare, "mute", reply, sizeof(reply)) != 0 &&
          errno == ENOTSUP && reply[0] == '\0');
    CHECK(fart_radio_ctl_request(NULL, "mute", NULL, 0) != 0 &&
          errno == EINVAL);
}

int main(void)
{
    test_helper();
    test_open_errors();
    test_no_requests();
    if (fails) {
        fprintf(stderr, "%d checks failed\n", fails);
        return 1;
    }
    printf("radio control: ok\n");
    return 0;
}
