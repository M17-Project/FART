/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The TUN interface radio0 of the IP adapter (Linux). */
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "station.h"

int fd_tun_open(char *name, size_t name_size)
{
    struct ifreq ifr;
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return -1;

    memset(&ifr, 0, sizeof(ifr));
    /* IFF_NO_PI: the kernel gives raw IP packets, no extra header. */
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    if (name && name[0])
        strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);

    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        close(fd);
        return -1;
    }
    if (name && name_size) {
        strncpy(name, ifr.ifr_name, name_size - 1);
        name[name_size - 1] = '\0';
    }
    return fd;
}
