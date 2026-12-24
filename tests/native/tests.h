#pragma once

// Declared in one place and run from main.cpp in a fixed order: the wrapper
// keeps one process-wide context and a few cached operations, so the tests share
// state and their order has to be readable.

void test_axis_order_geographic();
void test_axis_order_projected();
void test_axis_order_polar();
void test_axis_order_polar_from_3d();
void test_axis_order_compound();
void test_axis_order_vertical_only();
void test_operation_selected_per_coordinate_cell();
void test_grids_needed_names_per_region();
void test_transform_many_agrees_with_repeated_transform();
void test_transform_many_reports_first_failing_point();
void test_transform_many_reports_pair_level_failure();
void test_ballpark_only_pair();
void test_strict_transform_across_grid_arrival();
void test_geoid_applies_outside_declared_extent();
void test_vertical_only_source_round_trips();
void test_describe_reports_operation();
void test_list_crs_is_local_to_the_point();
void test_list_crs_separates_vertical_from_horizontal();
void test_list_crs_filters_by_authority();
void test_list_crs_carries_what_a_chooser_needs();
void test_list_crs_rejects_a_point_it_cannot_use();
void test_list_crs_measures_areas_that_cross_the_antimeridian();
void test_proj_string_is_a_crs();
void test_fallback_answer_is_not_a_failure();
void test_projected_to_vertical_returns_lon_lat();
void test_crs_given_by_name_gains_its_height();
void test_strict_refuses_height_from_2d_source();
void test_catalog_strict_selection();
void test_catalog_strict_wants_the_grid_proj_retries_with();
void test_gdal_wkt1_prefix_drops_area_of_use();
