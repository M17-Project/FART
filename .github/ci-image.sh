#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The prebuilt images of the CI jobs in the container registry of GitHub,
# ghcr.io/OWNER/REPO/NAME:TAG (lower case), made from docker/NAME.Dockerfile
# with docker/ as the build context. TAG is a hash of the Dockerfile and of
# the files that its COPY lines name, so an image is built and pushed only
# when one of these files changes, and every other run pulls it.
#
#   .github/ci-image.sh ensure NAME...
#       The job ci-image. For each NAME it writes NAME=REF to $GITHUB_OUTPUT
#       when the image REF exists. A missing image is built and pushed
#       first when PUSH is true, and otherwise (a pull request from a fork,
#       whose token cannot push) the output is NAME= and the jobs fall back.
#   .github/ci-image.sh pull NAME REF LOCAL
#       A job that runs docker itself (sim, wireshark, the documents): pull
#       REF and tag it as LOCAL, or build docker/NAME.Dockerfile as LOCAL
#       when REF is empty or cannot be pulled.
#
# Environment: GITHUB_REPOSITORY, GITHUB_ACTOR, GITHUB_OUTPUT, RUNNER_TEMP,
# REGISTRY_TOKEN (the token of the run) and PUSH. The login goes into a
# Docker configuration in RUNNER_TEMP, because self-hosted runners may share
# one home directory, and a token in the shared configuration would be used
# by another job after this one ended and the token expired.

set -eu

export DOCKER_CONFIG="${RUNNER_TEMP:?}/ci-image-docker"
mkdir -p "$DOCKER_CONFIG"
repo=$(printf '%s' "${GITHUB_REPOSITORY:?}" | tr '[:upper:]' '[:lower:]')

# The tag of docker/$1.Dockerfile: the first 16 hex digits of a SHA-256 over
# the Dockerfile and the sources of its COPY lines (options such as --chmod
# are skipped, the last word is the destination).
tag() {
    files=$(sed -n 's/^COPY[[:space:]]\{1,\}//p' "docker/$1.Dockerfile" |
        awk '{ for (i = 1; i < NF; i++) if ($i !~ /^--/) print $i }')
    # shellcheck disable=SC2086
    (cd docker && sha256sum "$1.Dockerfile" $files) | sha256sum | cut -c1-16
}

# A failed login is not an error: a public image can be pulled without one.
login() {
    printf '%s\n' "${REGISTRY_TOKEN:-}" |
        docker login ghcr.io -u "${GITHUB_ACTOR:?}" --password-stdin >/dev/null 2>&1 ||
        echo "no login to ghcr.io, only public images can be used" >&2
}

case ${1:-} in
ensure)
    shift
    login
    for name; do
        ref=ghcr.io/$repo/$name:$(tag "$name")
        if docker manifest inspect "$ref" >/dev/null 2>&1; then
            echo "$ref exists"
        elif [ "${PUSH:-false}" = true ]; then
            echo "$ref is missing, building it"
            # The label links a new package to the repository, so that
            # the token of the run may push to it and read it.
            docker build -f "docker/$name.Dockerfile" -t "$ref" \
                --label "org.opencontainers.image.source=https://github.com/$GITHUB_REPOSITORY" docker
            # The first push of a new package uploads the layers and
            # creates the package, but ghcr.io refuses its manifest with
            # "denied". The second push finds the package and succeeds, as
            # seen with each of the three images on their first run.
            docker push "$ref" || docker push "$ref"
            docker image inspect -f "$ref: {{.Size}} bytes unpacked" "$ref"
        else
            echo "$ref is missing and this run cannot push it, the jobs build it themselves"
            ref=
        fi
        echo "$name=$ref" >>"${GITHUB_OUTPUT:?}"
    done
    ;;
pull)
    name=${2:?} ref=${3-} local=${4:?}
    if [ -n "$ref" ] && login && docker pull -q "$ref"; then
        docker tag "$ref" "$local"
    else
        docker build -f "docker/$name.Dockerfile" -t "$local" docker
    fi
    docker image inspect -f "$local: {{.Size}} bytes unpacked" "$local"
    ;;
*)
    echo "usage: ci-image.sh ensure NAME... | pull NAME REF LOCAL" >&2
    exit 2
    ;;
esac
