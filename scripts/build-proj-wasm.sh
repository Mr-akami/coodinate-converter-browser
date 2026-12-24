#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJ_DIR="${ROOT_DIR}/third_party/proj"
BUILD_DIR="${ROOT_DIR}/build/proj-wasm"
DIST_DIR="${ROOT_DIR}/dist"
WRAPPER_SRC="${ROOT_DIR}/src/proj_wasm.cpp"
DEPS_DIR="${ROOT_DIR}/build/wasm-deps"
DEPS_SRC_DIR="${DEPS_DIR}/src"
DEPS_INSTALL_DIR="${DEPS_DIR}/install"

WITH_TIFF="${WITH_TIFF:-1}"
WITH_ZLIB="${WITH_ZLIB:-1}"
FORCE_REBUILD="${FORCE_REBUILD:-0}"

# Every object that ends up in the link must be built with the same exception
# model and the same LTO setting; mixing them breaks unwinding at runtime
# without any build-time error. Defined once and passed to SQLite, zlib,
# libtiff, PROJ and the wrapper.
WASM_CODEGEN_FLAGS="-fwasm-exceptions -flto"

if [[ ! -d "${PROJ_DIR}" ]]; then
  echo "PROJ submodule not found at ${PROJ_DIR}."
  echo "Run:"
  echo "  git submodule update --init --recursive"
  exit 1
fi

if ! command -v emcmake >/dev/null 2>&1; then
  echo "emcmake not found. Please activate emsdk first."
  exit 1
fi

if ! command -v emcc >/dev/null 2>&1; then
  echo "emcc not found. Please activate emsdk first."
  exit 1
fi

EXE_SQLITE3="$(command -v sqlite3 || true)"
if [[ -z "${EXE_SQLITE3}" ]]; then
  echo "sqlite3 binary not found. Install sqlite3 and retry."
  exit 1
fi

# The PROJ build directory holds a CMake cache with the previous compile flags
# and the objects built from them, so a flag change only takes effect if it is
# discarded together with the dependency archives.
if [[ "${FORCE_REBUILD}" == "1" ]]; then
  rm -rf "${BUILD_DIR}"
fi

mkdir -p "${BUILD_DIR}"
mkdir -p "${DIST_DIR}"
mkdir -p "${DEPS_SRC_DIR}"
mkdir -p "${DEPS_INSTALL_DIR}/lib"
mkdir -p "${DEPS_INSTALL_DIR}/include"

# Downloads FILE from URL unless present, and stops unless it has this SHA-256.
fetch() {
  local file="$1" url="$2" sha256="$3"
  [[ -f "${file}" ]] || curl -fL -o "${file}" "${url}"
  echo "${sha256}  ${file}" | sha256sum -c - >/dev/null || {
    echo "${file} does not have the expected SHA-256; delete it and retry."
    exit 1
  }
}

SQLITE_VERSION="3440200"
SQLITE_AMALGAMATION_DIR="${DEPS_SRC_DIR}/sqlite3_amalgamation"
SQLITE_ZIP="sqlite-amalgamation-${SQLITE_VERSION}.zip"
SQLITE_LIB="${DEPS_INSTALL_DIR}/lib/libsqlite3.a"
SQLITE_INC="${DEPS_INSTALL_DIR}/include/sqlite3.h"

if [[ "${FORCE_REBUILD}" == "1" ]]; then
  rm -f "${SQLITE_LIB}" "${SQLITE_INC}"
fi

if [[ ! -f "${SQLITE_LIB}" || ! -f "${SQLITE_INC}" ]]; then
  echo "Building SQLite3 (amalgamation)..."
  mkdir -p "${SQLITE_AMALGAMATION_DIR}"
  pushd "${SQLITE_AMALGAMATION_DIR}" >/dev/null
  fetch "${SQLITE_ZIP}" "https://sqlite.org/2023/${SQLITE_ZIP}" \
    833be89b53b3be8b40a2e3d5fedb635080e3edb204957244f3d6987c2bb2345f
  unzip -qo "${SQLITE_ZIP}"
  mv "sqlite-amalgamation-${SQLITE_VERSION}"/* .
  rmdir "sqlite-amalgamation-${SQLITE_VERSION}"

  emcc sqlite3.c \
    -c \
    -O3 \
    ${WASM_CODEGEN_FLAGS} \
    -DSQLITE_THREADSAFE=1 \
    -o sqlite3.o
  emar rcs "${SQLITE_LIB}" sqlite3.o
  cp sqlite3.h "${SQLITE_INC}"
  popd >/dev/null
fi

ZLIB_LIB="${DEPS_INSTALL_DIR}/lib/libz.a"
ZLIB_INC="${DEPS_INSTALL_DIR}/include/zlib.h"
if [[ "${WITH_ZLIB}" == "1" ]]; then
  if [[ "${FORCE_REBUILD}" == "1" ]]; then
    rm -f "${ZLIB_LIB}" "${ZLIB_INC}"
  fi
  if [[ ! -f "${ZLIB_LIB}" || ! -f "${ZLIB_INC}" ]]; then
    echo "Building zlib..."
    ZLIB_DIR="${DEPS_SRC_DIR}/zlib-1.3.1"
    mkdir -p "${DEPS_SRC_DIR}"
    pushd "${DEPS_SRC_DIR}" >/dev/null
    fetch v1.3.1.zip "https://github.com/madler/zlib/archive/refs/tags/v1.3.1.zip" \
      50b24b47bf19e1f35d2a21ff36d2a366638cdf958219a66f30ce0861201760e6
    unzip -qo v1.3.1.zip
    popd >/dev/null

    pushd "${ZLIB_DIR}" >/dev/null
    rm -rf build_wasm
    mkdir -p build_wasm

    # Avoid SHARED target name collision on emscripten/ninja
    sed -i '/add_library(zlib SHARED/d' CMakeLists.txt
    sed -i '/target_include_directories(zlib /d' CMakeLists.txt
    sed -i '/set_target_properties(zlib /d' CMakeLists.txt
    sed -i 's/install(TARGETS zlib zlibstatic/install(TARGETS zlibstatic/g' CMakeLists.txt

    # zlib declares `project(zlib C)`, so only the C flags are consumed.
    emcmake cmake -S . -B build_wasm \
      -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="${WASM_CODEGEN_FLAGS}" \
      -DCMAKE_INSTALL_PREFIX="${DEPS_INSTALL_DIR}" \
      -DBUILD_SHARED_LIBS=OFF \
      -DZLIB_BUILD_EXAMPLES=OFF
    cmake --build build_wasm -j "${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
    cmake --install build_wasm

    if [[ -f "${DEPS_INSTALL_DIR}/lib/libzlibstatic.a" ]]; then
      cp "${DEPS_INSTALL_DIR}/lib/libzlibstatic.a" "${ZLIB_LIB}"
    fi
    popd >/dev/null
  fi
fi

TIFF_LIB="${DEPS_INSTALL_DIR}/lib/libtiff.a"
TIFF_INC="${DEPS_INSTALL_DIR}/include/tiff.h"
if [[ "${WITH_TIFF}" == "1" ]]; then
  if [[ "${WITH_ZLIB}" != "1" ]]; then
    echo "WITH_TIFF=1 requires WITH_ZLIB=1."
    exit 1
  fi
  if [[ "${FORCE_REBUILD}" == "1" ]]; then
    rm -f "${TIFF_LIB}" "${TIFF_INC}"
  fi
  if [[ ! -f "${TIFF_LIB}" || ! -f "${TIFF_INC}" ]]; then
    echo "Building libtiff..."
    TIFF_VERSION="4.7.0"
    TIFF_DIR="${DEPS_SRC_DIR}/tiff-${TIFF_VERSION}"
    pushd "${DEPS_SRC_DIR}" >/dev/null
    fetch "tiff-${TIFF_VERSION}.tar.gz" \
      "https://download.osgeo.org/libtiff/tiff-${TIFF_VERSION}.tar.gz" \
      67160e3457365ab96c5b3286a0903aa6e78bdc44c4bc737d2e486bcecb6ba976
    tar -xzf "tiff-${TIFF_VERSION}.tar.gz"
    popd >/dev/null

    pushd "${TIFF_DIR}" >/dev/null
    rm -rf build_wasm
    mkdir -p build_wasm
    emcmake cmake -S . -B build_wasm \
      -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="${WASM_CODEGEN_FLAGS}" \
      -DCMAKE_CXX_FLAGS="${WASM_CODEGEN_FLAGS}" \
      -DCMAKE_INSTALL_PREFIX="${DEPS_INSTALL_DIR}" \
      -DBUILD_SHARED_LIBS=OFF \
      -Dtiff-tools=OFF \
      -Dtiff-tests=OFF \
      -Dtiff-contrib=OFF \
      -Dtiff-docs=OFF \
      -Djpeg=OFF \
      -Dzlib=ON \
      -Dlzma=OFF \
      -Dzstd=OFF \
      -Dwebp=OFF \
      -Djbig=OFF \
      -DHAVE_MMAP:BOOL=OFF \
      -DCMAKE_PREFIX_PATH="${DEPS_INSTALL_DIR}" \
      -DZLIB_INCLUDE_DIR="${DEPS_INSTALL_DIR}/include" \
      -DZLIB_LIBRARY="${ZLIB_LIB}"
    cmake --build build_wasm -j "${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
    cmake --install build_wasm
    popd >/dev/null
  fi
fi

PROJ_CMAKE_ARGS=(
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_CXX_FLAGS="${WASM_CODEGEN_FLAGS}"
  -DCMAKE_C_FLAGS="${WASM_CODEGEN_FLAGS}"
  -DBUILD_SHARED_LIBS=OFF
  -DBUILD_TESTING=OFF
  -DBUILD_APPS=OFF
  -DENABLE_CURL=OFF
  -DENABLE_TIFF=$( [[ "${WITH_TIFF}" == "1" ]] && echo ON || echo OFF )
  -DEMBED_RESOURCE_FILES=OFF
  -DEXE_SQLITE3="${EXE_SQLITE3}"
  -DSQLite3_INCLUDE_DIR="${DEPS_INSTALL_DIR}/include"
  -DSQLite3_LIBRARY="${SQLITE_LIB}"
)

if [[ "${WITH_TIFF}" == "1" ]]; then
  PROJ_CMAKE_ARGS+=(
    -DTIFF_INCLUDE_DIR="${DEPS_INSTALL_DIR}/include"
    -DTIFF_LIBRARY_RELEASE="${TIFF_LIB}"
    -DZLIB_INCLUDE_DIR="${DEPS_INSTALL_DIR}/include"
    -DZLIB_LIBRARY="${ZLIB_LIB}"
  )
fi

emcmake cmake -S "${PROJ_DIR}" -B "${BUILD_DIR}" "${PROJ_CMAKE_ARGS[@]}"

cmake --build "${BUILD_DIR}" -j "${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"

if [[ ! -f "${WRAPPER_SRC}" ]]; then
  echo "Wrapper not found at ${WRAPPER_SRC}."
  echo "Library build is complete. Add wrapper and re-run to produce Wasm bundle."
  exit 0
fi

FINAL_LIBS=("${BUILD_DIR}/lib/libproj.a" "${SQLITE_LIB}")
if [[ "${WITH_TIFF}" == "1" ]]; then
  FINAL_LIBS+=("${TIFF_LIB}" "${ZLIB_LIB}")
fi

emcc "${WRAPPER_SRC}" "${FINAL_LIBS[@]}" \
  -O3 \
  ${WASM_CODEGEN_FLAGS} \
  -I "${BUILD_DIR}/src" \
  -I "${PROJ_DIR}/src" \
  -I "${DEPS_INSTALL_DIR}/include" \
  -sMODULARIZE=1 \
  -sEXPORT_ES6=1 \
  -sENVIRONMENT=web,worker,node \
  -sFILESYSTEM=1 \
  -sFORCE_FILESYSTEM=1 \
  -sALLOW_MEMORY_GROWTH=1 \
  -sEXPORTED_FUNCTIONS='["_pw_init","_pw_transform","_pw_transform_many","_pw_describe","_pw_list_crs","_pw_grids_needed","_pw_missing_grids","_pw_refresh_after_grid_write","_pw_set_grid_catalog","_pw_last_missing","_malloc","_free"]' \
  -sEXPORTED_RUNTIME_METHODS='["ccall","FS","NODEFS","HEAP32","HEAPF64","UTF8ToString"]' \
  -lworkerfs.js \
  -lnodefs.js \
  -o "${DIST_DIR}/proj_wasm.js"

echo "Wasm bundle created at ${DIST_DIR}/proj_wasm.js"
