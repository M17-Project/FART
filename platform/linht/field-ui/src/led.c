/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "led.h"

#ifdef FU_HAVE_LINHT_CTRL
#include <liblinht-ctrl.h>
#endif

static int state = -1;         /* -1 = not set yet */

void fu_led_set(bool on)
{
    if (state == (int)on)
        return;
    state = on;
#ifdef FU_HAVE_LINHT_CTRL
    /* The line is requested at the first call and then held. */
    linht_ctrl_green_led_set(on);
#endif
}

void fu_led_close(void)
{
    fu_led_set(false);
#ifdef FU_HAVE_LINHT_CTRL
    linht_ctrl_gpio_release_all();
#endif
}

bool fu_led_available(void)
{
#ifdef FU_HAVE_LINHT_CTRL
    return true;
#else
    return false;
#endif
}
