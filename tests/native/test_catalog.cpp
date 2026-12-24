#include <proj_wasm.h>

#include <cmath>
#include <filesystem>
#include <string>

#include "harness.h"
#include "support.h"
#include "tests.h"

namespace fs = std::filesystem;

namespace {

constexpr int STRICT = 0;
constexpr double TOL_DEG = 1e-9;
constexpr double TOL_M = 1e-4;

// A Florida East (ftUS) point on NAVD88: the operation PROJ runs needs GEOID18
// and a chain of NADCON5 grids, and drops to a geoid-less one when any of them
// is not mounted.
constexpr const char* FL_SRC = "EPSG:2236+6360";
constexpr const char* FL_DST = "EPSG:4979";
constexpr pwtest::Coord FL_POINT{940505.12, 681727.461, 24.978};
constexpr const char* FL_GEOID = "us_noaa_g2018u0.tif";

// EGM2008 height: the best operation names the 1x1 grid, which no data set
// ships; native PROJ falls back to the 2.5x2.5 one.
constexpr const char* EGM08_SRC = "EPSG:32654+3855";
constexpr pwtest::Coord EGM08_POINT{380000.0, 3950000.0, 50.0};

void check_matches_reference(const char* label, const char* src,
                             pwtest::Coord input) {
  pwtest::Coord result = input;
  PW_CHECK_INT(pw_transform(src, FL_DST, STRICT, &result.x, &result.y, &result.z), 0);
  const pwtest::Coord expected = pwtest::reference_transform(src, FL_DST, input);
  if (!(std::fabs(result.x - expected.x) <= TOL_DEG &&
        std::fabs(result.y - expected.y) <= TOL_DEG &&
        std::fabs(result.z - expected.z) <= TOL_M)) {
    PW_FAIL(std::string(label) + " = (" + pwtest::format_double(result.x) +
            ", " + pwtest::format_double(result.y) + ", " +
            pwtest::format_double(result.z) + "), expected (" +
            pwtest::format_double(expected.x) + ", " +
            pwtest::format_double(expected.y) + ", " +
            pwtest::format_double(expected.z) + ")");
  }
}

}  // namespace

// With a catalog, strict wants what native PROJ runs with every catalog grid
// on disk, at the point, and names the unmounted grids it needs.
void test_catalog_strict_selection() {
  std::string names;
  for (const auto& entry : fs::directory_iterator(PW_TEST_DATA_DIR)) {
    const std::string name = entry.path().filename().string();
    if (name != "proj.db") names += name + "\n";
  }
  const std::string catalog = std::string(PW_TEST_WORK_DIR) + "/catalog";
  fs::remove_all(catalog);
  PW_CHECK_INT(pw_set_grid_catalog(catalog.c_str(), names.c_str()), 0);

  check_matches_reference("EGM2008 through the 2.5x2.5 grid", EGM08_SRC,
                          EGM08_POINT);

  const fs::path geoid = fs::path(pwtest::data_dir()) / FL_GEOID;
  fs::remove(geoid);
  PW_CHECK_INT(pw_refresh_after_grid_write(), 0);

  pwtest::Coord point = FL_POINT;
  PW_CHECK_INT(pw_transform(FL_SRC, FL_DST, STRICT, &point.x, &point.y, &point.z), 5);
  const std::string missing = pw_last_missing();
  if (missing.find(std::string("\"") + FL_GEOID + "\"") == std::string::npos ||
      missing.find("\"x\":940505.12") == std::string::npos) {
    PW_FAIL("pw_last_missing does not name the geoid at the point: " + missing);
  }
  PW_CHECK_INT(pw_missing_grids(FL_SRC, FL_DST, &FL_POINT.x, 1), 5);

  // A pair whose every candidate needs an unmounted grid cannot even be built;
  // that is still a missing grid, not a bad CRS.
  const fs::path egm96 = fs::path(pwtest::data_dir()) / "us_nga_egm96_15.tif";
  fs::remove(egm96);
  PW_CHECK_INT(pw_refresh_after_grid_write(), 0);
  pwtest::Coord chatham{-177.15960923, -44.67266175, 122.0};
  PW_CHECK_INT(pw_transform("EPSG:4979", "EPSG:5773", STRICT, &chatham.x, &chatham.y, &chatham.z), 5);
  fs::create_symlink(fs::absolute(fs::path(PW_TEST_DATA_DIR) / "us_nga_egm96_15.tif"), egm96);
  PW_CHECK_INT(pw_refresh_after_grid_write(), 0);
  PW_CHECK_INT(pw_transform("EPSG:4979", "EPSG:5773", STRICT, &chatham.x, &chatham.y, &chatham.z), 0);
  PW_CHECK_NEAR(chatham.z, 116.76212066, 1e-6);

  fs::create_symlink(fs::absolute(fs::path(PW_TEST_DATA_DIR) / FL_GEOID), geoid);
  PW_CHECK_INT(pw_refresh_after_grid_write(), 0);
  PW_CHECK_INT(pw_missing_grids(FL_SRC, FL_DST, &FL_POINT.x, 1), 0);
  check_matches_reference("Florida once GEOID18 is mounted", FL_SRC, FL_POINT);
}

// AUSGeoid2020 has no data at this offshore point, so PROJ goes on to the
// operation over AUSGeoid09. Strict has to ask for that grid too. Reference:
// cs2cs with every grid on disk.
void test_catalog_strict_wants_the_grid_proj_retries_with() {
  const std::string catalog = std::string(PW_TEST_WORK_DIR) + "/catalog-retry";
  const std::string names = "au_ga_AUSGeoid2020_20180201.tif\nau_ga_AUSGeoid09_V1.01.tif\n";
  fs::remove_all(catalog);
  PW_CHECK_INT(pw_set_grid_catalog(catalog.c_str(), names.c_str()), 0);
  const fs::path retried = fs::path(pwtest::data_dir()) / "au_ga_AUSGeoid09_V1.01.tif";
  fs::remove(retried);
  PW_CHECK_INT(pw_refresh_after_grid_write(), 0);

  const pwtest::Coord offshore{150.40267461614908, -11.628478617637498, 48.0};
  pwtest::Coord point = offshore;
  PW_CHECK_INT(pw_transform("EPSG:9464", "EPSG:10605", STRICT, &point.x, &point.y, &point.z), 5);
  if (std::string(pw_last_missing()).find("au_ga_AUSGeoid09_V1.01.tif") == std::string::npos) {
    PW_FAIL(std::string("the retried grid is not named: ") + pw_last_missing());
  }

  fs::create_symlink(fs::absolute(fs::path(PW_TEST_DATA_DIR) / retried.filename()), retried);
  PW_CHECK_INT(pw_refresh_after_grid_write(), 0);
  point = offshore;
  PW_CHECK_INT(pw_transform("EPSG:9464", "EPSG:10605", STRICT, &point.x, &point.y, &point.z), 0);
  PW_CHECK_NEAR(point.z, 116.03616017, 1e-6);
}

// GDALWKT1:3D:<def> is the CRS GDAL builds from GeoTIFF keys (WKT1, no area
// of use) promoted to 3D. EPSG:3490 (California zone 1, ftUS) at a point south
// of its area: PROJ picks a different NAD83(NSRS2007) -> WGS 84 operation for
// the 3D CRS with and without the area. Reference: the WKT C++ sc-tilers built.
void test_gdal_wkt1_prefix_drops_area_of_use() {
  constexpr pwtest::Coord SIGN{6421332.4, 1097545.7, 358.7};
  const auto run = [&](const char* src) {
    pwtest::Coord c = SIGN;
    PW_CHECK_INT(pw_transform(src, "EPSG:4979", 1, &c.x, &c.y, &c.z), 0);
    return c;
  };
  const pwtest::Coord plain = run("EPSG:3490");
  const pwtest::Coord wkt1 = run("GDALWKT1:3D:EPSG:3490");
  // cs2cs with the C++ WKT gives (37.842689899, -122.485375215).
  if (!(std::fabs(wkt1.x - -122.485375215) < 1e-8 && std::fabs(wkt1.y - 37.842689899) < 1e-8)) {
    PW_FAIL("GDALWKT1:3D:EPSG:3490 = (" + pwtest::format_double(wkt1.x) + ", " +
            pwtest::format_double(wkt1.y) + "), expected the C++ CRS result");
  }
  if (!(std::fabs(plain.x - -122.485362034) < 1e-8)) {
    PW_FAIL("EPSG:3490 no longer takes the other operation: " + pwtest::format_double(plain.x));
  }
}
