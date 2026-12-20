# Build environment for the chiaki-ng New Nintendo 3DS port.
FROM devkitpro/devkitarm:latest

# nanopb's generator needs the Python protobuf module.
RUN apt-get update \
 && apt-get install -y --no-install-recommends python3-protobuf python3-setuptools protobuf-compiler \
 && rm -rf /var/lib/apt/lists/*

# Make sure the 3DS libraries chiaki needs are present and current.
RUN dkp-pacman -Sy --noconfirm --needed \
      libctru citro2d citro3d 3dstools \
      3ds-mbedtls 3ds-libopus 3ds-curl 3ds-libjson-c 3ds-zlib 3ds-pkg-config \
 && yes | dkp-pacman -Scc

WORKDIR /build/chiaki
