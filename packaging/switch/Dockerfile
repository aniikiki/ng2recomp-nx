FROM debian:trixie-slim AS host
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get -y install --no-install-recommends \
    ca-certificates git cmake clang-19 lld-19 llvm-19 ninja-build g++ make python3 pkg-config libzstd-dev \
    libx11-dev libx11-xcb-dev libxcb1-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev \
    libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev libegl-dev \
    libgbm-dev libdrm-dev libvulkan-dev libpulse-dev libpipewire-0.3-dev libasound2-dev libdbus-1-dev \
    libudev-dev libusb-1.0-0-dev libavcodec-dev libavutil-dev libavformat-dev libswscale-dev libswresample-dev \
    nasm xz-utils libxxhash-dev libfmt-dev
WORKDIR /work

FROM host AS smoke
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get -y install --no-install-recommends \
    mesa-vulkan-drivers xvfb xauth scrot libxkbcommon-x11-0

FROM devkitpro/devkita64:20260219 AS switch
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get -y install --no-install-recommends \
    spirv-cross glslang-tools spirv-tools libxxhash-dev libzstd-dev libfmt-dev
WORKDIR /work
