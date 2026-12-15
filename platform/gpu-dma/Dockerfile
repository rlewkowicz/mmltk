# syntax=docker/dockerfile:1
FROM mmltk_build
ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      bc bison flex libelf-dev libssl-dev kmod rsync cpio xz-utils python3 zstd \
      libncurses-dev git patch openssl curl ca-certificates \
    && rm -rf /var/lib/apt/lists/*
ARG MMLTK_IMAGE_FINGERPRINT
LABEL com.mmltk.input-fingerprint="${MMLTK_IMAGE_FINGERPRINT}"
ENTRYPOINT ["python3", "-I", "/source/platform/gpu-dma/build-package"]
