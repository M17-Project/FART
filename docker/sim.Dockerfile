# Build and test image for the FART software simulation.
# The integration tests need TUN and network namespaces, so they run
# in a container with NET_ADMIN and SYS_ADMIN (see scripts/sim-docker.sh).
# tshark decodes the MAC captures with tools/wireshark/fart.lua
# (scripts/test-wireshark.sh). iptables: the firewall of the LinHT link mode
# (platform/linht/link/link-sim-docker.sh). nftables: the NAT of
# fart-uplink (scripts/sim-uplink.sh).
FROM ubuntu:26.04
RUN echo "wireshark-common wireshark-common/install-setuid boolean false" | debconf-set-selections \
    && apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build pkg-config libasound2-dev \
        iproute2 iputils-ping iperf3 procps python3 ca-certificates tshark iptables nftables \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
