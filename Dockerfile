# Builds and serves lightning's web mode (`--serve`) in a container: a tiny
# Debian runtime with just the compiled binary, its shared libraries, and
# the static webroot/ frontend -- no dev toolchain, no source tree.
#
# Usage:
#   docker build -t lightning .
#   docker run --rm -p 8080:8080 -v lightning-tiles:/var/cache/lightning lightning
#
# Build-time knobs (see deploy.sh for a wrapper around all of this):
#   --build-arg LIGHTNING_REPO=https://github.com/you/your-fork.git
#   --build-arg LIGHTNING_REF=some-branch-or-tag
#   --build-arg REPO_SUBDIR=subdir-if-the-repo-nests-the-source

# ---------- stage 1: build -------------------------------------------------
FROM debian:bookworm-slim AS builder

ARG LIGHTNING_REPO=https://github.com/dylan7474/lightning.git
ARG LIGHTNING_REF=main
ARG REPO_SUBDIR=.

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        git \
        build-essential \
        pkg-config \
        libwebsockets-dev \
        libjson-c-dev \
        libncurses-dev \
        libcurl4-openssl-dev \
        libpng-dev \
    && rm -rf /var/lib/apt/lists/*

RUN git clone --depth 1 --branch "$LIGHTNING_REF" "$LIGHTNING_REPO" /src

WORKDIR /src/${REPO_SUBDIR}
RUN make

# ---------- stage 2: runtime -----------------------------------------------
FROM debian:bookworm-slim AS runtime

ARG REPO_SUBDIR=.

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libwebsockets17 \
        libjson-c5 \
        libncurses6 \
        libcurl4 \
        libpng16-16 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --home-dir /app --shell /usr/sbin/nologin lightning

WORKDIR /app
COPY --from=builder /src/${REPO_SUBDIR}/lightning ./lightning
COPY --from=builder /src/${REPO_SUBDIR}/webroot ./webroot

# Tile cache: get_cache_dir() falls back to $XDG_CACHE_HOME, so pointing it
# here keeps fetched OSM tiles on a mountable volume across container
# restarts/upgrades instead of re-fetching from OSM every time.
ENV XDG_CACHE_HOME=/var/cache/lightning
RUN mkdir -p /var/cache/lightning && chown -R lightning:lightning /app /var/cache/lightning
VOLUME /var/cache/lightning

USER lightning
EXPOSE 8080

# lat/lon/radius (home marker + proximity alert) are optional -- see
# deploy.sh for how to pass them through as LIGHTNING_ARGS.
ENTRYPOINT ["./lightning", "--serve", "--port=8080", "--webroot=/app/webroot"]
