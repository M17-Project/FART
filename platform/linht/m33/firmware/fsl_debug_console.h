/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The firmware has no debug console, because the console UART of the NXP
 * evaluation board is not free on the LinHT. rpmsg-lite includes this
 * header of the SDK for its env_print, and this one turns it off.
 */
#ifndef FSL_DEBUG_CONSOLE_H_
#define FSL_DEBUG_CONSOLE_H_
#define DEBUGCONSOLE_DISABLE 2U
#define SDK_DEBUGCONSOLE DEBUGCONSOLE_DISABLE
#define PRINTF(...) ((void)0)
#endif
