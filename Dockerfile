# Experimental: see docs/docker.md, including the one-off step that creates the
# first administrator before the first start.
#
# two-stage build. Builder stage has network access (CPM
# fetches every dependency from GitHub/sqlite.org at configure time — none
# are vendored except Threadix); CPM_SOURCE_CACHE is a BuildKit cache mount
# so a rebuild after a source-only change doesn't re-download anything.
# Runtime stage carries only the programs (kaarne, kaarne-index,
# kaarne-agent-host) and web/ — no compiler, no CPM cache, no source tree.
#
# Toolchain: Debian 13 "trixie" packages CMake 3.31.6 and GCC 14.2, both
# above this project's floor of CMake >=3.12/GCC >=13.1.

# ---- builder ----------------------------------------------------------
FROM debian:trixie-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        ninja-build \
        git \
        ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /build
COPY . .

# CPM_SOURCE_CACHE persists across builds via the cache mount below —
# without it, every `docker build` re-fetches nlohmann/tree-sitter x3/
# httplib/doctest/sqlite from scratch even when no source file changed.
ENV CPM_SOURCE_CACHE=/cpm
RUN --mount=type=cache,target=/cpm \
    cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DENABLE_TESTING=OFF \
    && cmake --build build --target kaarne-programs

# ---- runtime ------------------------------------------------------------
FROM debian:trixie-slim AS runtime

# curl: only dependency this stage adds beyond the base image, and only
# for the HEALTHCHECK below (a real GET /healthz, not just "is the port
# open"; /healthz is unauthenticated).
RUN apt-get update && apt-get install -y --no-install-recommends curl \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --create-home --home-dir /var/lib/kaarne --shell /usr/sbin/nologin kaarne

# Renamed kaarned here, at the copy step, rather than renaming the CMake
# target itself — "kaarne" stays the build-tree/executable-target name
# everywhere else in this repo; "kaarned" is this deployment artifact's own
# name, kept local to this file.
COPY --from=builder /build/build/kaarne /usr/local/bin/kaarned
COPY --from=builder /build/build/kaarne-index /usr/local/bin/kaarne-index
# The per-session agent host: the server finds it beside its own executable.
COPY --from=builder /build/build/kaarne-agent-host /usr/local/bin/kaarne-agent-host
COPY --from=builder /build/web /usr/local/share/kaarne/web

# The SQLite rule: the database must live on genuinely
# local storage, never a network mount — a named volume mounted here is
# the container-native way to honor that (as opposed to a bind mount to a
# host path that might itself be a network share).
VOLUME ["/var/lib/kaarne"]
USER kaarne
WORKDIR /var/lib/kaarne

ENV KAARNE_HTTP_PORT=8779
# 0.0.0.0: every host/LAN peer reaches kaarne as one bridge address, so a content view is not
# bound to a peer here.
ENV KAARNE_HTTP_BIND=0.0.0.0
ENV KAARNE_PROJECT_ROOT=/var/lib/kaarne
# The dashboard copied above. Set explicitly: the server would otherwise look
# for web/ in the working directory (the data volume) and beside the binary.
ENV KAARNE_WEB_ROOT=/usr/local/share/kaarne/web
EXPOSE 8779

HEALTHCHECK --interval=30s --timeout=3s --start-period=5s --retries=3 \
    CMD curl --fail --silent http://127.0.0.1:8779/healthz || exit 1

ENTRYPOINT ["/usr/local/bin/kaarned"]
