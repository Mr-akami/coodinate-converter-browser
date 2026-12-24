#!/usr/bin/env bash
set -euo pipefail

# Makes a small proj-data directory from public sources: proj.db as the PROJ
# submodule builds it, and the grids the native, unit and smoke tests use. For
# machines without the full set, such as CI. Run build-proj-native.sh first.
#
# Usage: scripts/fetch-test-data.sh <out>

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:?usage: fetch-test-data.sh <out>}"

GRIDS=(
  au_ga_AUSGeoid09_V1.01.tif
  au_ga_AUSGeoid2020_20180201.tif
  be_ign_bd72lb72_etrs89lb08.tif
  jp_gsi_gsigeo2011.tif
  us_nga_egm08_25.tif
  us_nga_egm96_15.tif
  us_noaa_g2018u0.tif
  us_noaa_nadcon5_nad27_nad83_1986_alaska.tif
  us_noaa_nadcon5_nad27_nad83_1986_conus.tif
  us_noaa_nadcon5_nad83_1986_nad83_1992_alaska.tif
  us_noaa_nadcon5_nad83_1986_nad83_harn_conus.tif
  us_noaa_nadcon5_nad83_1992_nad83_2007_alaska.tif
  us_noaa_nadcon5_nad83_2007_nad83_2011_alaska.tif
  us_noaa_nadcon5_nad83_2007_nad83_2011_conus.tif
  us_noaa_nadcon5_nad83_fbn_nad83_2007_conus.tif
  us_noaa_nadcon5_nad83_harn_nad83_fbn_conus.tif
)

mkdir -p "${OUT}"
cp "${ROOT_DIR}/build/proj-native/data/proj.db" "${OUT}/proj.db"
for grid in "${GRIDS[@]}"; do
  [[ -f "${OUT}/${grid}" ]] || curl -fsSL --retry 3 -o "${OUT}/${grid}" "https://cdn.proj.org/${grid}"
done
