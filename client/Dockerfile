# Build image of ds5-usbip-client: Debian 11 (glibc 2.31) so the binary runs on
# Ubuntu 20.04+ and every newer distribution. PipeWire, ALSA and D-Bus are only
# needed as headers: the binary loads them with dlopen at run time.
#   docker buildx build --builder default -f client/Dockerfile --output build/client-release .
FROM debian:bullseye AS build
# Debian 11 is archived (end of LTS): use archive.debian.org. PipeWire 0.3.65
# headers from backports (the stream API used here exists since 0.3.19).
RUN rm -f /etc/apt/sources.list.d/* \
 && printf '%s\n' \
      'deb [check-valid-until=no] http://archive.debian.org/debian bullseye main' \
      'deb [check-valid-until=no] http://archive.debian.org/debian-security bullseye-security main' \
      'deb [check-valid-until=no] http://archive.debian.org/debian bullseye-backports main' > /etc/apt/sources.list \
 && apt-get update \
 && apt-get install -y --no-install-recommends g++ make pkg-config libasound2-dev libdbus-1-dev python3 \
 && (apt-get install -y --no-install-recommends -t bullseye-backports libpipewire-0.3-dev || apt-get install -y --no-install-recommends libpipewire-0.3-dev) \
 && rm -rf /var/lib/apt/lists/*
COPY . /src
WORKDIR /src
# Agents and CI can build a subset: --build-arg MAKE_TARGETS="build/client/rtp.o".
ARG MAKE_TARGETS="client test-client"
RUN make clean && make $MAKE_TARGETS && if [ -f build/ds5-usbip-client ]; then strip build/ds5-usbip-client; fi

FROM scratch
COPY --from=build /src/build/ds5-usbip-client /
