# syntax=docker/dockerfile:1
# Build and run boxcast on Debian 13 (trixie).

FROM debian:trixie-slim AS build
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential ca-certificates python3 \
    libssl-dev libturbojpeg0-dev libpulse-dev \
    libx11-dev libxtst-dev libxfixes-dev libxdamage-dev libxext-dev \
    libjson-c-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN make -j"$(nproc)" boxcast

FROM debian:trixie-slim
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    libssl3t64 libturbojpeg0 libpulse0 \
    libx11-6 libxtst6 libxfixes3 libxdamage1 libxext6 \
    libjson-c5 \
    pulseaudio-utils \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/boxcast /usr/local/bin/boxcast
EXPOSE 8443
ENTRYPOINT ["/usr/local/bin/boxcast"]
CMD ["--port", "8443", "--http"]
