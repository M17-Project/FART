/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The table of the radio backends of fartd. A backend is a pair: a
 * sample path (struct fart_radio, fart/radio.h) and the control of the
 * RF path that goes with it (struct fart_radio_ctl). [radio] backend
 * names the entry, and a restart of fartd chooses another one.
 *
 * The entries of the core are virtual (the simulated medium of
 * fart-channeld), virtual-split (the same with the front end in a second
 * process) and alsa (the PCM devices of an I/Q transceiver, built
 * with libasound). A platform adds its own entries with the CMake
 * function fart_radio_backend() of the top CMakeLists.txt: its file
 * defines a const struct fd_backend, and the build lists it in the
 * table. The core never names them.
 */
#ifndef FD_BACKEND_H
#define FD_BACKEND_H

#include <stddef.h>

#include "burstlog.h"
#include "config.h"
#include "fart/radio.h"

/* The simulated medium: it has no RF path, so a frequency is only stored,
 * the [radio] sim_* keys apply, and a helper of ctl_cmd ([radio]
 * sim_helper) belongs to the station and not to the radio. */
#define FD_BACKEND_MEDIUM  0x1u
/* recv() fails with EPROTO when the stream carries no valid samples, and
 * fart_radio_reopen() with the same stream sets the transceiver up again
 * (fd_radio_recover()). */
#define FD_BACKEND_RECOVER 0x2u
/* The front end runs elsewhere (fart_radio_set_fe()): the station gets
 * events, block powers and spectrum rows, samples only on request. */
#define FD_BACKEND_SPLIT   0x4u

struct obuf;

struct fd_backend {
    const char *name;
    unsigned flags;
    /* The control: 0 with *ctl the owner of the RF path, or NULL when
     * there is none (receive only); -1 on error (logged). */
    int (*ctl_open)(const struct fd_config *cfg, fart_radio_ctl_t **ctl);
    /* The sample path with that control (NULL = none). Unless the entry
     * is FD_BACKEND_MEDIUM, the radio takes the control and closes it in
     * fart_radio_close(). sink: where the events of a front end that runs
     * elsewhere go (FD_BACKEND_SPLIT); the other entries ignore it. NULL
     * on error (logged); the caller then closes the control. */
    fart_radio_t *(*open)(const struct fd_config *cfg, fart_radio_ctl_t *ctl,
                          const struct fart_fe_sink *sink);
    /* Optional: the counters of the backend in the section radio of the
     * control socket, with FD_RADIO_F(). */
    void (*show)(fart_radio_t *r, struct obuf *b);
    /* Optional: the state of a processor of the backend outside fartd,
     * for status.backend_state, into buf. NULL: the backend has none. */
    const char *(*state)(fart_radio_t *r, char *buf, size_t len);
    /* Optional: the counters of blocks or bursts that the radio damaged
     * (an overrun, a late or dropped TX block), for the burst log, into
     * f. Returns their number, up to max, always the same names. */
    unsigned (*faults)(fart_radio_t *r, struct fd_fault *f, unsigned max);
    /* Optional, for a radio that may start a burst later than
     * fart_radio_send_burst() returned (a front end that places it
     * itself): 1 with *moved the samples (sample index of the radio) by
     * which it started the burst handed over last later still, once it
     * knows; 0 while it does not. The burst log holds the tx line of the
     * burst until then. NULL: the start that send_burst gave is final. */
    int (*tx_moved)(fart_radio_t *r, uint32_t *moved);
};

/* The entry of `name`, or NULL when this fartd has none. */
const struct fd_backend *fd_backend_find(const char *name);
/* The flags of the entry of `name`, 0 when there is none. */
unsigned fd_backend_flags(const char *name);
/* The names of the table, separated by ", " (for error messages). */
void fd_backend_names(char *out, size_t len);

/* The stream of a hardware backend at the start: radio_rate, block_len
 * and tx_buffer_us of [radio], or of the [profile N] of the start profile
 * where it sets them (0 = the default of the backend). */
void fd_radio_stream_start(const struct fd_config *cfg, uint32_t *radio_rate,
                           uint32_t *block_len, uint32_t *tx_buffer_us);

/* The control of the core: the helper process of [radio] ctl_cmd, or
 * none when ctl_cmd is empty. */
int fd_ctl_helper_open(const struct fd_config *cfg, fart_radio_ctl_t **ctl);

/* One line of the control socket (ctl.c). */
void fd_ctl_out(struct obuf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
/* "radio.KEY=VALUE": KEY must have its row in ctl_fields.def (ctl_doc.h). */
#define FD_RADIO_F(b, key, fmt, ...) \
    ((void)CTL_F_radio_##key, fd_ctl_out(b, "radio." #key "=" fmt "\n", \
                                         __VA_ARGS__))

/* The entries of the core. */
extern const struct fd_backend fd_backend_virtual;
extern const struct fd_backend fd_backend_virtual_split;
#ifdef FART_HAVE_ALSA
extern const struct fd_backend fd_backend_alsa;
#endif

#endif /* FD_BACKEND_H */
