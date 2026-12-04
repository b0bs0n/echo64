FROM docker.io/library/ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    curl \
    git \
    python3 \
    gcc-aarch64-linux-gnu \
    binutils-aarch64-linux-gnu \
    bc \
    bison \
    flex \
    libssl-dev \
    libelf-dev \
    libncurses-dev \
    device-tree-compiler \
    u-boot-tools \
    cpio \
    kmod \
    rsync \
    lz4 \
    zstd \
    squashfs-tools \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /work
