# syntax=docker/dockerfile:1

FROM ubuntu:24.04 AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    ninja-build \
    libssl-dev \
    ca-certificates \
  && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake -S . -B /build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DRELTRAN_BUILD_TESTS=OFF \
      -DRELTRAN_BUILD_BENCHMARKS=OFF \
  && cmake --build /build --parallel \
  && cmake --install /build --prefix /opt/reltran

FROM ubuntu:24.04 AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    libssl3t64 \
    ca-certificates \
  && rm -rf /var/lib/apt/lists/* \
  && groupadd --system reltran \
  && useradd --system --gid reltran --create-home --home-dir /var/lib/reltran reltran

COPY --from=builder /opt/reltran /usr/local

RUN mkdir -p /var/lib/reltran/data && chown -R reltran:reltran /var/lib/reltran

USER reltran
WORKDIR /var/lib/reltran
VOLUME ["/var/lib/reltran/data"]

STOPSIGNAL SIGTERM

HEALTHCHECK --interval=30s --timeout=5s --start-period=5s --retries=3 \
  CMD reltran_server --version >/dev/null 2>&1 || exit 1

# Loopback-only security boundary preserved: bind 127.0.0.1:7432; do not bind 0.0.0.0 without TLS.
ENTRYPOINT ["reltran_server"]
CMD ["--host", "127.0.0.1", "--port", "7432", "--db", "/var/lib/reltran/data/reltran.rtdb", "--users", "/var/lib/reltran/data/users.db"]
