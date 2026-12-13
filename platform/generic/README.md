# FART on a generic Linux host

This directory has what a Linux host without a platform of its own needs
to run one or more instances of `fartd`: a systemd unit template and
example configurations. The radio itself still needs a backend and an RF
path helper of its board (see [`../README.md`](../README.md)). The
operator's manual describes the setup in the chapter "Roles, hotspot and
router".

| Path | What |
|---|---|
| `systemd/fartd@.service` | one `fartd` per radio: `fartd@NAME` reads `/etc/fart/fartd-NAME.ini`, listens on `/run/fart/fartd-NAME.ctl` and keeps its state in `/var/lib/fart/NAME/` |
| `examples/rru2/` | the example of a router with two radios, one for a backhaul and one for a hotspot: `fartd-bh.ini` (a backhaul pair of peers on profile 13), `fartd-ap.ini` (a hotspot whose uplink is the backhaul), `90-fart-router.conf` (forwarding set by the router), `routes.sh` (static routes) and `bird.conf` (OSPF point-to-multipoint or BGP over the backhaul) |
| `examples/dhcpcd/fart-pool6` | a dhcpcd hook that gives a hotspot the IPv6 prefix that the upstream network delegated (`fartctl pool6`) |

`cmake --install build --prefix /opt/fart` puts `fartd`, `fartctl` and
`fart-uplink` into `/opt/fart/bin`. The unit goes to
`/etc/systemd/system/`, and each instance gets its `fartd-NAME.ini` in
`/etc/fart/`.

The tests load both example configurations (`generic_config_bh`,
`generic_config_ap`), and `scripts/sim-uplink.sh two` runs the two
instances of the router with the same callsign in network namespaces.
`bird.conf` and the dhcpcd hook are not run by any test.
