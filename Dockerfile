FROM debian:bookworm-slim AS build

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates \
        cmake \
        g++ \
        git \
        libcurl4-openssl-dev \
        libsqlite3-dev \
        libssl-dev \
        ninja-build \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake -S . -B build -G Ninja \
        -DBUILD_TESTING=OFF \
        -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --parallel 2

FROM debian:bookworm-slim AS runtime

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates \
        curl \
        libcurl4 \
        libsqlite3-0 \
        libssl3 \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system hermes \
    && useradd --system --gid hermes --home-dir /data hermes \
    && install -d --owner=hermes --group=hermes /data

COPY --from=build /src/build/hermes-cpp /usr/local/bin/hermes-cpp
COPY --from=build /src/build/web /usr/local/share/hermes/web

ENV HERMES_DB_PATH=/data/state.db
ENV HERMES_WEB_ROOT=/usr/local/share/hermes/web
EXPOSE 8080
VOLUME ["/data"]
HEALTHCHECK --interval=30s --timeout=3s --start-period=30s --retries=3 \
    CMD ["curl", "--fail", "--silent", "http://127.0.0.1:8080/healthz"]

USER hermes
ENTRYPOINT ["/usr/local/bin/hermes-cpp"]
CMD ["serve", "--host", "0.0.0.0", "--port", "8080"]
