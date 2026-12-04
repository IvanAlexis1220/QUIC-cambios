#!/usr/bin/env bash
# Descarga y compila las dependencias en deps/ (ignorado por git), con commits fijos.
#   liquid-dsp  -> deps/install (lib + include)
#   picotls     -> deps/picotls  (compilado en el árbol, como espera picoquic)
#   picoquic    -> deps/picoquic
# Uso: scripts/fetch_deps.sh            (idempotente; vuelve a compilar si hace falta)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEPS="$ROOT/deps"
INSTALL="$DEPS/install"
JOBS="$(nproc)"

LIQUID_REPO=https://github.com/jgaeddert/liquid-dsp.git
LIQUID_REV=10041f70cebbe3b97887e75bb41e48b73dda1b23    # v1.8.3
PICOTLS_REPO=https://github.com/h2o/picotls.git
PICOTLS_REV=e999a3d9980843905b6c3b0f519c8a59fa45efdb
PICOQUIC_REPO=https://github.com/private-octopus/picoquic.git
PICOQUIC_REV=2a8c43fc7abce63c812ca13b09f6ff3f20221eff
GTEST_REPO=https://github.com/google/googletest.git
GTEST_REV=b514bdc898e2951020cbdca1304b75f5950d1f59     # v1.15.2 (solo para las pruebas)

mkdir -p "$DEPS" "$INSTALL"

checkout() { # repo rev dir
    local repo=$1 rev=$2 dir=$3
    if [ ! -d "$dir/.git" ]; then
        git clone --quiet "$repo" "$dir"
    fi
    git -C "$dir" fetch --quiet origin "$rev" 2>/dev/null || true
    git -C "$dir" checkout --quiet "$rev"
    git -C "$dir" submodule update --init --recursive --quiet
}

echo "==> liquid-dsp"
checkout "$LIQUID_REPO" "$LIQUID_REV" "$DEPS/liquid-dsp"
cmake -S "$DEPS/liquid-dsp" -B "$DEPS/liquid-dsp/build" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$INSTALL" -DBUILD_EXAMPLES=OFF -DBUILD_AUTOTESTS=OFF \
      -DBUILD_BENCHMARKS=OFF -DBUILD_SANDBOX=OFF >/dev/null
cmake --build "$DEPS/liquid-dsp/build" -j"$JOBS" >/dev/null
cmake --install "$DEPS/liquid-dsp/build" >/dev/null

echo "==> picotls"
checkout "$PICOTLS_REPO" "$PICOTLS_REV" "$DEPS/picotls"
( cd "$DEPS/picotls" && cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON . >/dev/null \
  && make -j"$JOBS" picotls-core picotls-openssl picotls-minicrypto picotls-fusion >/dev/null 2>&1 \
  || make -j"$JOBS" picotls-core picotls-openssl picotls-minicrypto >/dev/null )

echo "==> picoquic"
checkout "$PICOQUIC_REPO" "$PICOQUIC_REV" "$DEPS/picoquic"
( cd "$DEPS/picoquic" && cmake -DCMAKE_BUILD_TYPE=Release -DPICOQUIC_FETCH_PTLS=OFF \
      -DPTLS_INCLUDE_DIR="$DEPS/picotls/include" . >/dev/null \
  && make -j"$JOBS" picoquic-core picoquic-log >/dev/null )

echo "==> googletest"
checkout "$GTEST_REPO" "$GTEST_REV" "$DEPS/googletest"
cmake -S "$DEPS/googletest" -B "$DEPS/googletest/build" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$INSTALL" -DBUILD_GMOCK=OFF -DINSTALL_GTEST=ON >/dev/null
cmake --build "$DEPS/googletest/build" -j"$JOBS" >/dev/null
cmake --install "$DEPS/googletest/build" >/dev/null

echo "Listo. Libs:"
ls "$INSTALL"/lib*/libliquid* "$DEPS"/picotls/libpicotls-*.a "$DEPS"/picoquic/libpicoquic-*.a
