# Running in Docker

The published `gnado/esp8266-emulator` image bundles the emulator, GUI, virtual
network runner (libslirp) and ST7789 display model. Inside the container the
GUI listens on `0.0.0.0:8266`; publish the port only where you need it.

## Quick start

```sh
docker run --rm -p 127.0.0.1:8266:8266 \
  -v esp8266-emu-data:/data \
  gnado/esp8266-emulator
```

Open <http://localhost:8266/>. Uploaded images, ELF files and saved flash live
in the `/data` volume and survive container restarts.

To let guest firmware reach the internet through the virtual network, add
`--internet` after the image name:

```sh
docker run --rm -p 127.0.0.1:8266:8266 \
  -v esp8266-emu-data:/data \
  gnado/esp8266-emulator --internet
```

## Loading firmware

The easiest path is to drop `firmware.bin` and `firmware.elf` on the GUI page.
To boot an image at container start, mount its directory read-only and point
the emulator at it:

```sh
docker run --rm -p 127.0.0.1:8266:8266 \
  -v "$PWD/firmware:/firmware:ro" \
  gnado/esp8266-emulator \
  --bin /firmware/firmware.bin --elf /firmware/firmware.elf
```

The container runs as UID 10001. A host directory bind-mounted into it must be
readable by that user; the `/data` volume stays writable.

## Networking and security

- The libslirp virtual network runs inside the container. `--internet` lets the
  guest use the container's network, but `--net-forward` forwards to the
  container's loopback, not the host's. To inspect a firmware web server from
  the host, use `docker exec` or publish the port separately.
- The GUI has no authentication: anyone who can reach port 8266 can upload
  firmware. Publish the port on `127.0.0.1` only, or put an authenticating
  proxy in front of it.
- By default the GUI accepts a `Host` header naming `localhost`, a loopback
  name or an IP literal. If you open the UI through a reverse proxy under a
  DNS name, pass `--allow-host emu.example.com` (or
  `--allow-host emu.example.com:443`).

## Building the image

```sh
docker build -t esp8266-emulator .
docker run --rm -p 127.0.0.1:8266:8266 esp8266-emulator
```

The build has two stages: the first compiles `esp8266emu` and
`esp8266emu-net`, and the second carries only Python, the libslirp/glib runtime
libraries, the GUI and helper scripts. CI builds the image and checks that the
GUI answers on `/api/state`.
