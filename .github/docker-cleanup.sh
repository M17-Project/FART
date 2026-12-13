#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Last step of a CI job that used Docker on a self-hosted runner (the
# workflow skips it on a GitHub-hosted one, which is thrown away after
# the job). Self-hosted runners may share one Docker daemon, so every job
# tags its image with a name of its own (run id, attempt, job). This
# script removes what the job left behind: containers that survived a
# cancelled run, files in the workspace that a root container wrote, and
# the tag. The layers stay in the build cache.
#
# The containers of this job are the ones that mount the workspace or a
# directory in it. Each runner has its own workspace and runs one job at
# a time. The image cannot tell them apart, because two jobs that build
# the same Dockerfile get the same image ID under different tags.
#
#   .github/docker-cleanup.sh IMAGE      (run in the workspace)

IMAGE=${1:?usage: docker-cleanup.sh IMAGE}
WS=$(pwd -P)
status=0

for id in $(docker ps -aq); do
    for src in $(docker inspect -f '{{range .Mounts}}{{.Source}} {{end}}' "$id" 2>/dev/null); do
        case $src in
        "$WS" | "$WS"/*)
            echo "removing container $id because it mounts $src"
            docker rm -f "$id" >/dev/null || status=1
            break
            ;;
        esac
    done
done

if docker image inspect "$IMAGE" >/dev/null 2>&1; then
    if [ -n "$(find . ! -user "$(id -u)" -print -quit)" ]; then
        echo "changing the owner of the workspace files to $(id -un)"
        docker run --rm --entrypoint chown -v "$WS":/w "$IMAGE" -R "$(id -u):$(id -g)" /w || status=1
    fi
    docker image rm "$IMAGE" >/dev/null || echo "warning: could not remove the tag $IMAGE" >&2
fi
exit $status
