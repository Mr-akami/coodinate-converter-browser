#!/usr/bin/env bash
set -euo pipefail

# Compares the wrapper with cs2cs, built from the PROJ submodule, over random
# CRS pairs, then puts the same questions to the wasm module when it is built.
# PAIRS per seed, SEEDS and FROM (first seed) size the run; extra arguments
# (--lazy, --near lon,lat) go to tests/parity/cs2cs_parity.cpp.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -z "${IN_NIX_SHELL:-}" ]] && command -v nix >/dev/null 2>&1; then
  exec nix develop "${ROOT_DIR}" --command bash "${ROOT_DIR}/scripts/parity.sh" "$@"
fi

"${ROOT_DIR}/scripts/build-proj-native.sh" >/dev/null

PROJ_SRC="${ROOT_DIR}/third_party/proj/src"
DATA_DIR="$(realpath "${PROJ_TEST_DATA_DIR:-${ROOT_DIR}/third_party/sc-proj-data/proj}")"
OUT="${ROOT_DIR}/build/parity"
FROM="${FROM:-1}"
mkdir -p "${OUT}"
rm -f "${OUT}"/*.txt "${OUT}"/*.cases

build() {
  local out="$1"
  shift
  c++ -std=c++17 -O2 -w -I "${PROJ_SRC}" -I "${ROOT_DIR}/third_party/proj/include" \
    -I "${ROOT_DIR}/build/proj-native/src" -I "${ROOT_DIR}/src" "$@" \
    "${ROOT_DIR}/build/proj-native/lib/libproj.a" \
    $(pkg-config --libs libtiff-4 sqlite3 zlib) -lpthread -ldl -lm -o "${out}"
}
build "${OUT}/cs2cs" "${PROJ_SRC}"/apps/{cs2cs,emess,utils}.cpp
build "${OUT}/cs2cs_parity" "${ROOT_DIR}"/{src/proj_wasm,tests/parity/cs2cs_parity}.cpp

seq "${FROM}" "$((FROM + ${SEEDS:-8} - 1))" | xargs -P "${JOBS:-8}" -I{} bash -c '
  out="$1"; data="$2"; pairs="$3"; seed="$4"; shift 4
  "${out}/cs2cs_parity" "${out}/cs2cs" "${data}" "${pairs}" "${seed}" "$@" \
    --cases "${out}/${seed}.cases" > "${out}/${seed}.txt" 2>/dev/null || [[ $? -eq 1 ]]
' _ "${OUT}" "${DATA_DIR}" "${PAIRS:-40}" {} "$@"

echo "wrapper against cs2cs (differences in ${OUT}/*.txt)"
sed -n 's/^TALLY *\([0-9]*\)  \(same\|DIFF\)\([^[]*\).*/\1 \2\3/p' "${OUT}"/*.txt |
  awk '{ n = $1; $1 = ""; t[$0] += n } END { for (k in t) printf "%8d %s\n", t[k], k }' | sort -rn

status=0
grep -q '^DIFF' "${OUT}"/*.txt && status=1

if [[ -f "${ROOT_DIR}/dist/proj_wasm.wasm" && -f "${ROOT_DIR}/dist/lib/node.js" ]]; then
  echo "wasm against cs2cs"
  node "${ROOT_DIR}/tests/parity/wasm-parity.mjs" "${DATA_DIR}" "${OUT}"/*.cases 2>/dev/null || status=1
fi
exit "${status}"
