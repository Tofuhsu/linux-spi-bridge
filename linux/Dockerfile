# Build environment for the kernel, the modules and the Buildroot image.
FROM debian:stable-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential bc bison flex libssl-dev libelf-dev kmod cpio rsync xz-utils \
    unzip wget ca-certificates file python3 perl git device-tree-compiler sparse \
    && rm -rf /var/lib/apt/lists/*
RUN useradd -m build && mkdir /build && chown build:build /build
USER build
WORKDIR /build
