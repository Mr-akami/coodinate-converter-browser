#include <proj.h>
#include <proj_wasm.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

#include "harness.h"
#include "support.h"
#include "tests.h"

int main() {
  // The dev shell exports PROJ_LIB, and PROJ_DATA may be set by the caller.
  // The tests must see only the data directory they build themselves.
  unsetenv("PROJ_DATA");
  unsetenv("PROJ_LIB");

  char expected_version[32];
  std::snprintf(expected_version, sizeof(expected_version), "%d.%d.%d",
                PROJ_VERSION_MAJOR, PROJ_VERSION_MINOR, PROJ_VERSION_PATCH);
  if (std::strcmp(proj_info().version, expected_version) != 0) {
    std::fprintf(stderr,
                 "linked PROJ reports %s but the submodule headers say %s\n",
                 proj_info().version, expected_version);
    return 1;
  }

  try {
    pwtest::prepare_data_dir();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }

  const int rc = pw_init(pwtest::data_dir().c_str());
  if (rc != 0) {
    std::fprintf(stderr, "pw_init failed: %d\n", rc);
    return 1;
  }

  // test_strict_transform_across_grid_arrival adds the held-back grid to the
  // data directory, so it runs last.
  const pwtest::TestCase cases[] = {
      {"axis_order_geographic", test_axis_order_geographic},
      {"axis_order_projected", test_axis_order_projected},
      {"axis_order_polar", test_axis_order_polar},
      {"axis_order_polar_from_3d", test_axis_order_polar_from_3d},
      {"axis_order_compound", test_axis_order_compound},
      {"axis_order_vertical_only", test_axis_order_vertical_only},
      {"operation_selected_per_coordinate_cell",
       test_operation_selected_per_coordinate_cell},
      {"grids_needed_names_per_region", test_grids_needed_names_per_region},
      {"transform_many_agrees_with_repeated_transform",
       test_transform_many_agrees_with_repeated_transform},
      {"transform_many_reports_first_failing_point",
       test_transform_many_reports_first_failing_point},
      {"transform_many_reports_pair_level_failure",
       test_transform_many_reports_pair_level_failure},
      {"ballpark_only_pair", test_ballpark_only_pair},
      {"strict_transform_across_grid_arrival",
       test_strict_transform_across_grid_arrival, true},
      {"geoid_applies_outside_declared_extent",
       test_geoid_applies_outside_declared_extent, true},
      {"vertical_only_source_round_trips",
       test_vertical_only_source_round_trips},
      {"describe_reports_operation", test_describe_reports_operation},
      {"list_crs_is_local_to_the_point", test_list_crs_is_local_to_the_point},
      {"list_crs_separates_vertical_from_horizontal",
       test_list_crs_separates_vertical_from_horizontal, true},
      {"list_crs_filters_by_authority", test_list_crs_filters_by_authority},
      {"list_crs_carries_what_a_chooser_needs",
       test_list_crs_carries_what_a_chooser_needs},
      {"list_crs_rejects_a_point_it_cannot_use",
       test_list_crs_rejects_a_point_it_cannot_use},
      {"list_crs_measures_areas_that_cross_the_antimeridian",
       test_list_crs_measures_areas_that_cross_the_antimeridian},
      {"proj_string_is_a_crs",
       test_proj_string_is_a_crs},
      {"fallback_answer_is_not_a_failure",
       test_fallback_answer_is_not_a_failure},
      {"projected_to_vertical_returns_lon_lat",
       test_projected_to_vertical_returns_lon_lat},
      {"crs_given_by_name_gains_its_height",
       test_crs_given_by_name_gains_its_height},
      {"strict_refuses_height_from_2d_source",
       test_strict_refuses_height_from_2d_source},
      // Sets the catalog for the rest of the process, so it runs last.
      {"gdal_wkt1_prefix_drops_area_of_use",
       test_gdal_wkt1_prefix_drops_area_of_use},
      {"catalog_strict_selection", test_catalog_strict_selection},
      {"catalog_strict_wants_the_grid_proj_retries_with",
       test_catalog_strict_wants_the_grid_proj_retries_with},
  };

  return pwtest::run(cases, sizeof(cases) / sizeof(cases[0]), pwtest::has_custom_db());
}
