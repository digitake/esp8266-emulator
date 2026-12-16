# syntax=docker/dockerfile:1
#
# ESP8266 emulator with the local GUI, virtual network runner and ST7789 model.
# Build both binaries in a toolchain stage, then ship only Python and the
# runtime libraries. The GUI listens on 0.0.0.0 inside the container only; use
# `docker run -p 8266:8266` to publish it on the host's loopback interface.

FROM debian:bookworm-slim AS build

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      build-essential pkg-config libslirp-dev libglib2.0-dev \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY Makefile ./
COPY src ./src
RUN make build/esp8266emu build/esp8266emu-net

FROM debian:bookworm-slim

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      python3 libslirp0 libglib2.0-0 \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --uid 10001 --home-dir /home/emulator --create-home \
      --shell /usr/sbin/nologin emulator \
 && mkdir -p /data \
 && chown emulator:emulator /data

WORKDIR /app
COPY --from=build /src/build/esp8266emu /src/build/esp8266emu-net ./build/
COPY gui ./gui
COPY scripts ./scripts
COPY examples ./examples
COPY scenarios ./scenarios

USER emulator
EXPOSE 8266
VOLUME ["/data"]

ENTRYPOINT ["python3", "-I", "/app/gui/server.py", "--listen", "0.0.0.0", "--workdir", "/data"]
CMD ["--port", "8266"]
