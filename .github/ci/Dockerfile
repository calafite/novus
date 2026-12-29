# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# prebuilt ci toolchain images: one shared base and one published target for each
# kind of job, so that no job pulls a toolchain it does not use.
# the ci workflow names each image after the hash of this file, so every edit
# needs the new tag there; tools/check_ci_image.py prints it.

ARG MESON_VERSION=1.9.2
ARG NINJA_VERSION=1.13.0
ARG LLVM_VERSION=20
ARG CLANG_FORMAT_VERSION=21

# shared tools for every job. procps, rake and zstd stand in for tools that the
# hosted runner preinstalls: tests list processes, the mruby build drives rake,
# and the cache action picks its compression by whether zstd exists.
FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09 AS base
ARG MESON_VERSION
ARG NINJA_VERSION
LABEL org.opencontainers.image.source="https://github.com/calafite/novus"
ENV LANG=C.UTF-8

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        binutils bison ca-certificates curl git libc6-dev procps python3 \
        python3-venv rake ruby zstd \
    && rm -rf /var/lib/apt/lists/*

RUN python3 -m venv /opt/meson \
    && /opt/meson/bin/pip install --disable-pip-version-check --no-cache-dir \
        "meson==${MESON_VERSION}" "ninja==${NINJA_VERSION}"
ENV PATH="/opt/meson/bin:${PATH}"

# the hosted runner's user id keeps the mounted workspace writable and owned by
# the same user that git sees, and permission tests stay meaningful.
RUN groupadd --gid 1001 runner \
    && useradd --uid 1001 --gid 1001 --create-home --shell /bin/bash runner

# gcc build jobs.
FROM base AS gcc
RUN apt-get update \
    && apt-get install -y --no-install-recommends gcc-14 \
    && rm -rf /var/lib/apt/lists/*
USER 1001

# clang build jobs, including the sanitizer runtimes and symbolizer.
FROM base AS clang
ARG LLVM_VERSION
RUN install -d -m 0755 /etc/apt/keyrings \
    && curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
        -o /etc/apt/keyrings/apt.llvm.org.asc \
    && echo "deb [signed-by=/etc/apt/keyrings/apt.llvm.org.asc] https://apt.llvm.org/noble/ llvm-toolchain-noble-${LLVM_VERSION} main" \
        > /etc/apt/sources.list.d/llvm.list \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        "clang-${LLVM_VERSION}" "libclang-rt-${LLVM_VERSION}-dev" "llvm-${LLVM_VERSION}" \
    && rm -rf /var/lib/apt/lists/*
USER 1001

# convention gates and clang-tidy.
FROM base AS lint
ARG CLANG_FORMAT_VERSION
RUN install -d -m 0755 /etc/apt/keyrings \
    && curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key \
        -o /etc/apt/keyrings/apt.llvm.org.asc \
    && echo "deb [signed-by=/etc/apt/keyrings/apt.llvm.org.asc] https://apt.llvm.org/noble/ llvm-toolchain-noble-${CLANG_FORMAT_VERSION} main" \
        > /etc/apt/sources.list.d/llvm.list \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        gcc-14 ruby-minitest "clang-${CLANG_FORMAT_VERSION}" \
        "clang-tidy-${CLANG_FORMAT_VERSION}" "clang-format-${CLANG_FORMAT_VERSION}" \
    && rm -rf /var/lib/apt/lists/*
USER 1001
