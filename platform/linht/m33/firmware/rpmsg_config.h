/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Configuration of rpmsg-lite: the values of the NXP example str_echo
 * for the i.MX 93, with the static API, so that the bare metal firmware
 * needs no heap for the instance and the endpoint.
 */
#ifndef RPMSG_CONFIG_H_
#define RPMSG_CONFIG_H_
#define RL_MS_PER_INTERVAL (1)
#define RL_BUFFER_PAYLOAD_SIZE (496U)
#define RL_BUFFER_COUNT (256U)
#define RL_API_HAS_ZEROCOPY (1)
#define RL_USE_STATIC_API (1)
#define RL_CLEAR_USED_BUFFERS (0)
#define RL_USE_MCMGR_IPC_ISR_HANDLER (0)
#define RL_USE_ENVIRONMENT_CONTEXT (0)
#define RL_DEBUG_CHECK_BUFFERS (0)
#endif
