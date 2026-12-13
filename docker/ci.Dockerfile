# The image of the CI jobs build (gcc, clang, asan-ubsan), fe-m33, fe-32bit
# and reuse: the host compilers with the 32 bit libraries, the
# arm-none-eabi cross compiler of the Cortex-M33 and the REUSE tool
# (docker/ci-packages.sh has the list). CI pushes it to
# ghcr.io/OWNER/REPO/ci with a hash of this file and of ci-packages.sh as
# the tag, so it is built again only when one of the two files changes
# (.github/ci-image.sh). The image has libsystemd-dev, and the job clang
# removes it, because the clang build checks the code without sd-bus.
FROM ubuntu:26.04
COPY ci-packages.sh /tmp/
RUN sh /tmp/ci-packages.sh && rm /tmp/ci-packages.sh
