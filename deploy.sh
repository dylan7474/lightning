#!/usr/bin/env sh
# deploy.sh -- build and (re)run lightning's web mode in a container.
#
# Pulls source from GitHub, compiles it, and runs it: everything the
# Dockerfile does, wrapped with the docker invocations you'd otherwise have
# to remember (image tag, port mapping, a persistent tile-cache volume so
# restarts don't re-fetch every OSM tile, restart policy).
#
# Usage:
#   ./deploy.sh                              # build + (re)start on port 8080
#   ./deploy.sh --port 9000                  # different host port
#   ./deploy.sh --repo https://github.com/you/your-fork.git --ref your-branch
#   ./deploy.sh -- 51.5 -0.12 50             # extra args passed to `lightning`
#                                             # (lat lon radius_km -- see --help)
#
# Requires: docker.

set -eu

IMAGE=lightning
CONTAINER=lightning
PORT=8080
REPO=https://github.com/dylan7474/lightning.git
REF=main
SUBDIR=.
VOLUME=lightning-tiles
LIGHTNING_ARGS=""

while [ $# -gt 0 ]; do
    case "$1" in
        --port) PORT="$2"; shift 2 ;;
        --repo) REPO="$2"; shift 2 ;;
        --ref) REF="$2"; shift 2 ;;
        --subdir) SUBDIR="$2"; shift 2 ;;
        --image) IMAGE="$2"; shift 2 ;;
        --name) CONTAINER="$2"; shift 2 ;;
        --volume) VOLUME="$2"; shift 2 ;;
        --) shift; LIGHTNING_ARGS="$*"; break ;;
        -h|--help)
            sed -n '2,20p' "$0"
            exit 0
            ;;
        *) echo "deploy.sh: unrecognized argument: $1" >&2; exit 1 ;;
    esac
done

echo "==> building $IMAGE from $REPO@$REF (subdir=$SUBDIR)"
docker build \
    --build-arg LIGHTNING_REPO="$REPO" \
    --build-arg LIGHTNING_REF="$REF" \
    --build-arg REPO_SUBDIR="$SUBDIR" \
    -t "$IMAGE" \
    "$(dirname "$0")"

echo "==> ensuring tile-cache volume $VOLUME exists"
docker volume create "$VOLUME" >/dev/null

if docker ps -a --format '{{.Names}}' | grep -qx "$CONTAINER"; then
    echo "==> removing existing container $CONTAINER"
    docker rm -f "$CONTAINER" >/dev/null
fi

echo "==> starting $CONTAINER on port $PORT"
# The image's ENTRYPOINT already bakes in --serve --port=8080 --webroot=...;
# anything here is appended to that, e.g. optional `lat lon [radius_km]`.
docker run -d \
    --name "$CONTAINER" \
    --restart unless-stopped \
    -p "$PORT:8080" \
    -v "$VOLUME:/var/cache/lightning" \
    "$IMAGE" \
    $LIGHTNING_ARGS

echo "==> up: http://localhost:$PORT/  (logs: docker logs -f $CONTAINER)"
