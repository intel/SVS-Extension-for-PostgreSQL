#!/bin/bash

set -euo pipefail

source "$(dirname "${BASH_SOURCE[0]}")/config"

# Clear any previous install first so a stale file from an older SVS_TAG (or
# the other build mode) can't linger.
rm -rf "$SVS_INSTALL_DIR"
mkdir -p "$SVS_INSTALL_DIR"

if [[ "$SVS_BUILD_FROM_SOURCE" != 1 ]]; then
    # SVS ships its C API as a ready-to-use prebuilt x86-64 tree
    # (lib/ + include/svs/c/); just download and extract it.
    curl -fsSL "$SVS_URL" | tar xz -C "$SVS_INSTALL_DIR"
    exit 0
fi

# Source build (non-x86-64 hosts, or SVS_BUILD_FROM_SOURCE=1).
if [[ -d "$SVS_SRC_DIR" ]]; then
    echo "Directory $SVS_SRC_DIR already exists. Skipping clone..." >&2
else
    git clone --recurse-submodules "$SVS_REPO" "$SVS_SRC_DIR"
fi
(cd "$SVS_SRC_DIR" && git fetch --tags -q origin && git checkout -q "$SVS_TAG" \
    && git submodule update --init --recursive)

# Configure from scratch so a stale CMake cache from a previous tag or
# option set can't carry over.
rm -rf "$SVS_BUILD_DIR"

cmake -S "${SVS_SRC_DIR}/bindings/c" \
      -B "$SVS_BUILD_DIR" \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
      -DSVS_RUNTIME_ENABLE_LVQ_LEANVEC="$SVS_ENABLE_LVQ_LEANVEC" \
      -DCMAKE_INSTALL_PREFIX="$SVS_INSTALL_DIR"

cmake --build "$SVS_BUILD_DIR" -j"$(nproc)"
cmake --install "$SVS_BUILD_DIR"
