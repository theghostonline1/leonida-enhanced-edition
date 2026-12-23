# Build image for Leonida Enhanced Edition: the compiler VI-Patch's release ELFs were built with, and a newer SDK.
#
# VI-Patch 1.9.2's ELFs carry `.comment` "Ubuntu clang version 18.1.8 (20ubuntu8)" and "Linker: Ubuntu LLD 18.1.8":
# clang-18 from Ubuntu 26.04, with the PS5 Payload SDK v0.42 release zip. This image uses the v0.50 zip with a later SDK
# commit installed over it: v0.42 has no kernel offsets for firmware 14.00 to 14.22, and v0.50 has none for 14.23 (nor
# 14.40 and 14.42). Once a release has them, the zip alone is enough again. The radio parts also need nasm and xxd (radiocustom), gcc and
# binutils (the in-game caves), cmake and ninja (the radio player), and rev from bsdextrautils (the SDK's prospero-ar).
#
#   docker build -t leonida-ee-build build        (build/build.sh does this)
FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl unzip make python3 git file \
      clang-18 lld-18 llvm-18 llvm-18-dev \
      gcc libc6-dev binutils nasm xxd cmake ninja-build bsdextrautils \
 && rm -rf /var/lib/apt/lists/*

ARG SDK_TAG=v0.50
ARG SDK_SHA256=2993a69e52fea04a32bf1753318fc60b3f918ab635bdf946870e7d1849557bb2
RUN curl -fsSL -o /tmp/sdk.zip "https://github.com/ps5-payload-dev/sdk/releases/download/${SDK_TAG}/ps5-payload-sdk.zip" \
 && echo "${SDK_SHA256}  /tmp/sdk.zip" | sha256sum -c - \
 && unzip -q /tmp/sdk.zip -d /opt \
 && rm /tmp/sdk.zip \
 && test -x /opt/ps5-payload-sdk/bin/prospero-clang

ENV PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk LLVM_CONFIG=/usr/bin/llvm-config-18

# "Added 14.42 Support", 2026-12-23. git checks what it fetched against this hash.
ARG SDK_COMMIT=dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0
RUN git init -q /tmp/sdk && cd /tmp/sdk \
 && git fetch -q --depth 1 https://github.com/ps5-payload-dev/sdk "$SDK_COMMIT" && git checkout -q FETCH_HEAD \
 && make DESTDIR=/opt/ps5-payload-sdk install >/dev/null \
 && cd / && rm -rf /tmp/sdk
WORKDIR /src
