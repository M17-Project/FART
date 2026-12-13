# Out-of-tree kernel modules for the LinHT (platform/linht/m33/kmod): the
# aarch64 cross compiler, git for the pinned sources, and what the kernel
# build needs up to vmlinux. GCC 13 of Ubuntu 24.04, as the GCC 13.3 of the
# Yocto build of the image.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        make gcc libc6-dev gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu \
        flex bison bc libelf-dev libssl-dev kmod cpio python3 git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
