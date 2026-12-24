#include <proj_wasm.h>

#include "harness.h"
#include "support.h"
#include "tests.h"

// One case per way the wrapper used to part from cs2cs. Expected values are the
// output of cs2cs 9.7.1 over the same data directory, put in lon,lat order.
// tests/parity compares the two over random CRS pairs.

namespace {

constexpr int STRICT = 0;
constexpr int ALLOW_BALLPARK = 1;
constexpr double TOL = 1e-8;

void check(const char* src, const char* dst, pwtest::Coord input, pwtest::Coord expected) {
  pwtest::Coord c = input;
  PW_CHECK_INT(pw_transform(src, dst, ALLOW_BALLPARK, &c.x, &c.y, &c.z), 0);
  PW_CHECK_NEAR(c.x, expected.x, TOL);
  PW_CHECK_NEAR(c.y, expected.y, TOL);
  PW_CHECK_NEAR(c.z, expected.z, 1e-6);
}

}  // namespace

void test_proj_string_is_a_crs() {
  check("+proj=utm +zone=54 +datum=WGS84", "EPSG:4326", {382000.0, 3940000.0, 5.0},
        {139.697381996012, 35.596709490031, 5.0});
}

// The accurate candidate fails at this point and proj_trans answers with a
// fallback, leaving errno set behind a valid result.
void test_fallback_answer_is_not_a_failure() {
  check("EPSG:5957", "EPSG:7900", {100433.568204, 2097255.435547, 63.0},
        {17.51029803, 67.84449157, 63.0});
}

// PROJ answers in the geographic CRS under the projected source, latitude
// first, even though UTM itself is easting first.
void test_projected_to_vertical_returns_lon_lat() {
  check("EPSG:32654", "EPSG:5773", {380000.0, 3950000.0, 50.0},
        {139.6738201417, 35.6866094838, 13.1394789492});
}

void test_crs_given_by_name_gains_its_height() {
  check("WGS 84", "WGS 84 + EGM96 height", {139.7671, 35.6812, 40.0},
        {139.7671, 35.6812, 3.5559873532});
  check("EPSG:4326", "WGS 84 + EGM96 height", {139.7671, 35.6812, 40.0},
        {139.7671, 35.6812, 40.0});
}

// A 2D source says nothing about what its height is measured from, so there is
// no accurate way to a depth. Strict used to hand the height back untouched and
// call it a success, where cs2cs at least turns it into -63.
void test_strict_refuses_height_from_2d_source() {
  double x = -0.89;
  double y = 38.33;
  double z = 63.0;
  PW_CHECK_INT(pw_transform("EPSG:4326", "EPSG:5831", STRICT, &x, &y, &z), 6);
}
