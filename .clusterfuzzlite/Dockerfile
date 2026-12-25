# ClusterFuzzLite build image for the libFuzzer targets in fuzz/
# (fuzz/README.md, "ClusterFuzzLite").  Ubuntu 24.04 base-builder, pinned
# by digest; .clusterfuzzlite/project.yaml selects the matching runner.
FROM gcr.io/oss-fuzz-base/base-builder:ubuntu-24-04@sha256:ef1a4280f887012c6ddd016b51e4452455902aacb2bb0f5d33ff03b9f17be0dd

# The base image's clang 22 builds against libstdc++ (not its libc++):
# the system Arrow/Parquet, Boost and the compression libraries are
# libstdc++ builds.  gtopt needs libstdc++ 14 (g++-14), the builder only
# has 13.  CMake >= 3.31.6 (the builder ships 3.29): Kitware's release
# tarball, checked against its SHA-256.
ARG CMAKE_VERSION=3.31.12
ARG CMAKE_SHA256=0dc2e9a6860f06bf10bd8fadc03e35d9eeb4df46e33763a7e480e987758f385c
# Apache Arrow APT source package (keyring + sources entry), pinned by hash.
ARG ARROW_APT_SOURCE=apache-arrow-apt-source_26.0.1-1_all.deb
ARG ARROW_APT_SOURCE_SHA256=72dc6adc218237e61b49cd73056ede68860fe525e1ed766a237d6a3e16933a80
# Arrow/Parquet: exactly the audited pin, read from tools/dep_audit.lock
# (rows pkg-config:arrow / pkg-config:parquet; the configure refuses any
# other).  Never a second copy of the number here: a hard-coded 24.0.0-1
# outlived the move of the pin to 26.0.1 and every ClusterFuzzLite build
# failed at configure (cmake_local/ArrowPin.cmake) until it was noticed.
# ARROW_DEB_REVISION is the Debian revision of the Apache APT packages.
ARG ARROW_DEB_REVISION=1
COPY tools/dep_audit.lock /tmp/dep_audit.lock

RUN arrow_pin=$(awk '$1 == "pkg-config:arrow" {print $2}' /tmp/dep_audit.lock) \
 && parquet_pin=$(awk '$1 == "pkg-config:parquet" {print $2}' /tmp/dep_audit.lock) \
 && test -n "$arrow_pin" && test "$arrow_pin" = "$parquet_pin" \
 && apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates curl g++-14 ninja-build pkg-config zip \
      libboost-container-dev zlib1g-dev libzstd-dev liblz4-dev \
      libsnappy-dev libsodium-dev \
 && curl -fsSLo /tmp/cmake.tar.gz \
      "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz" \
 && echo "${CMAKE_SHA256}  /tmp/cmake.tar.gz" | sha256sum -c - \
 && tar -xzf /tmp/cmake.tar.gz -C /opt \
 && ln -sf "/opt/cmake-${CMAKE_VERSION}-linux-x86_64/bin/cmake" /usr/local/bin/cmake \
 && curl -fsSLo "/tmp/${ARROW_APT_SOURCE}" \
      "https://packages.apache.org/artifactory/arrow/ubuntu/pool/noble/main/a/apache-arrow-apt-source/${ARROW_APT_SOURCE}" \
 && echo "${ARROW_APT_SOURCE_SHA256}  /tmp/${ARROW_APT_SOURCE}" | sha256sum -c - \
 && apt-get install -y --no-install-recommends "/tmp/${ARROW_APT_SOURCE}" \
 && apt-get update \
 && apt-get install -y --no-install-recommends \
      "libarrow-dev=${arrow_pin}-${ARROW_DEB_REVISION}" \
      "libparquet-dev=${parquet_pin}-${ARROW_DEB_REVISION}" \
 && rm -rf /tmp/cmake.tar.gz "/tmp/${ARROW_APT_SOURCE}" /tmp/dep_audit.lock \
      /var/lib/apt/lists/*

COPY . $SRC/gtopt
WORKDIR $SRC/gtopt
COPY .clusterfuzzlite/build.sh $SRC/
