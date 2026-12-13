/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Resource table of the firmware for remoteproc of Linux: two virtio
 * devices of type rpmsg (virtio id 7) with two vrings each, at the
 * addresses of board.h. The first is the link that the NXP firmwares use
 * for SRTM and stays unused here; Linux names the reserved memory of the
 * vrings by the index of the device, so both must be declared. The
 * layout is the one of struct resource_table and struct fw_rsc_vdev in
 * include/linux/remoteproc.h of Linux.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "board.h"
#include "fw.h"
#include "rpmsg_lite.h"

#define RSC_VDEV            3u
#define VIRTIO_ID_RPMSG     7u
#define VIRTIO_RPMSG_F_NS   1u  /* name service announcements */
#define RESOURCE_TABLE_ADDR 0x2001e000u
#define RESOURCE_TABLE_SIZE 0x1000u

struct rsc_vring {
    uint32_t da, align, num, notifyid, pa;
} __attribute__((packed));

struct rsc_vdev {
    uint32_t type, id, notifyid, dfeatures, gfeatures, config_len;
    uint8_t status, num_of_vrings, reserved[2];
    struct rsc_vring vring[2];
} __attribute__((packed));

struct table {
    uint32_t version, num, reserved[2];
    uint32_t offset[2];
    struct rsc_vdev vdev[2];
} __attribute__((packed));

__attribute__((section(".resource_table"), used)) static const struct table resources = {
    .version = 1u,
    .num = 2u,
    .offset = { offsetof(struct table, vdev[0]), offsetof(struct table, vdev[1]) },
    .vdev = {
        { RSC_VDEV, VIRTIO_ID_RPMSG, 0u, VIRTIO_RPMSG_F_NS, 0u, 0u, 0u, 2u, { 0u, 0u },
          { { VDEV0_VRING_BASE, VRING_ALIGN, RL_BUFFER_COUNT, 0u, 0u },
            { VDEV0_VRING_BASE + VRING_SIZE, VRING_ALIGN, RL_BUFFER_COUNT, 1u, 0u } } },
        { RSC_VDEV, VIRTIO_ID_RPMSG, 1u, VIRTIO_RPMSG_F_NS, 0u, 0u, 0u, 2u, { 0u, 0u },
          { { VDEV1_VRING_BASE, VRING_ALIGN, RL_BUFFER_COUNT, 2u, 0u },
            { VDEV1_VRING_BASE + VRING_SIZE, VRING_ALIGN, RL_BUFFER_COUNT, 3u, 0u } } },
    },
};

/* A copy at the fixed address where remoteproc looks for it when the M33
 * was started before Linux. The TCM has ECC, so it is cleared first. */
FART_COLD void copy_resource_table(void)
{
    memset((void *)RESOURCE_TABLE_ADDR, 0, RESOURCE_TABLE_SIZE);
    memcpy((void *)RESOURCE_TABLE_ADDR, &resources, sizeof(resources));
}
