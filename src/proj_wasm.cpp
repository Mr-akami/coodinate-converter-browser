#include "proj_wasm.h"

#include <proj.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

struct ContextDeleter {
  void operator()(PJ_CONTEXT* ctx) const { proj_context_destroy(ctx); }
};
struct PjDeleter {
  void operator()(PJ* pj) const { proj_destroy(pj); }
};
struct ObjListDeleter {
  void operator()(PJ_OBJ_LIST* list) const { proj_list_destroy(list); }
};
struct FactoryContextDeleter {
  void operator()(PJ_OPERATION_FACTORY_CONTEXT* factory) const {
    proj_operation_factory_context_destroy(factory);
  }
};

using ContextPtr = std::unique_ptr<PJ_CONTEXT, ContextDeleter>;
using PjPtr = std::unique_ptr<PJ, PjDeleter>;
using ObjListPtr = std::unique_ptr<PJ_OBJ_LIST, ObjListDeleter>;
using FactoryContextPtr =
    std::unique_ptr<PJ_OPERATION_FACTORY_CONTEXT, FactoryContextDeleter>;

/* Two CRS in one context, with the axis swaps that turn JS order (lon,lat or
   easting,northing) into what PROJ reads and writes for them. */
struct CrsPair {
  PjPtr src;
  PjPtr dst;
  bool swap_in = false;
  bool swap_out = false;
};

struct Operation {
  PjPtr pj;
  bool swap_in = false;
  bool swap_out = false;
};

/*
 * The candidates strict mode chooses from for one (src, dst), in the context
 * they were listed with. Kept alive because PROJ caches each operation's area
 * in the list, which is what makes a per-point choice cheap after the first.
 */
struct StrictCandidate {
  /* -1 not checked yet, 0 runnable, 1 needs an unmounted grid. */
  signed char missing = -1;
  /* On its own and over the mounted grids; built when first needed. */
  PjPtr op;
};

struct StrictSelection {
  PJ_CONTEXT* ctx = nullptr;
  ObjListPtr list;
  int count = 0;
  bool swap_in = false;
  std::vector<StrictCandidate> candidates;
  /* Source x,y to WGS 84 lon,lat, near enough to test an area of use. */
  PjPtr to_lon_lat;
};

/* What has been worked out for one (src, dst). Each part is filled on first use. */
struct PairState {
  std::string src;
  std::string dst;
  Operation strict_op;
  Operation ballpark_op;
  StrictSelection selection;
};

/* Building an operation costs milliseconds and running one well under a
   microsecond, so a caller alternating between a few pairs must not rebuild. */
constexpr std::size_t kMaxPairs = 8;

/* ctx is declared first so it is destroyed last: calling proj_destroy on a PJ
   after its PJ_CONTEXT has been destroyed is undefined. */
struct WrapperState {
  ContextPtr ctx;
  /* Same database, plus a directory of empty placeholders for every grid the
     Data Origin can supply: listing operations here with missing grids
     discarded gives the candidates native PROJ would see with the whole
     catalog on disk. Null when no catalog was set (Node, native). */
  ContextPtr catalog_ctx;
  std::string data_dir;
  std::string catalog_dir;
  /* Most recently used first. */
  std::list<PairState> pairs;
  /* JSON of the last strict refusal for a missing grid (pw_last_missing). */
  std::string last_missing;
};

WrapperState& state() {
  static WrapperState instance;
  return instance;
}

/* False when the directory holds no database PROJ can open. */
bool apply_data_dir(PJ_CONTEXT* ctx, const std::string& data_dir) {
  if (data_dir.empty()) return true;

  const char* paths[1] = {data_dir.c_str()};
  proj_context_set_search_paths(ctx, 1, paths);

  const std::string db_path = data_dir + "/proj.db";
  return proj_context_set_database_path(ctx, db_path.c_str(), nullptr, nullptr) != 0;
}

PairState& pair_state(const char* src, const char* dst) {
  std::list<PairState>& pairs = state().pairs;
  for (auto it = pairs.begin(); it != pairs.end(); ++it) {
    if (it->src != src || it->dst != dst) continue;
    pairs.splice(pairs.begin(), pairs, it);
    return pairs.front();
  }
  if (pairs.size() >= kMaxPairs) pairs.pop_back();
  pairs.emplace_front();
  pairs.front().src = src;
  pairs.front().dst = dst;
  return pairs.front();
}

/* Mounted grids first, so a grid present in both resolves to the real file. */
void apply_catalog_dir(PJ_CONTEXT* ctx) {
  const WrapperState& s = state();
  const char* paths[2] = {s.data_dir.c_str(), s.catalog_dir.c_str()};
  proj_context_set_search_paths(ctx, 2, paths);
  const std::string db_path = s.data_dir + "/proj.db";
  proj_context_set_database_path(ctx, db_path.c_str(), nullptr, nullptr);
}

/*
 * create_crs: proj_create, plus "GDALWKT1:[3D:]<def>", which round-trips
 * <def> through GDAL-flavoured WKT1 (and then promotes it to 3D). That is the
 * CRS GDAL builds for GeoTIFF keys naming an EPSG code (libgeotiff's
 * GTIFGetOGISDefn), promoted and renamed when its heights get a unit: same
 * datum and projection, but no area of use, which changes the operation PROJ
 * picks for a 3D source.
 */
bool starts_with(const char* text, const char* prefix) {
  return std::strncmp(text, prefix, std::strlen(prefix)) == 0;
}

/* PROJ reads a bare "+proj=..." as a conversion; cs2cs reads it as a CRS. Same
   rule as pj_add_type_crs_if_needed (crs_to_crs.cpp), which is not exported. */
PJ* create_crs_as_cs2cs(PJ_CONTEXT* ctx, const char* text) {
  const bool proj_string = starts_with(text, "proj=") || starts_with(text, "+proj=") ||
                           starts_with(text, "+init=") || starts_with(text, "+title=");
  if (!proj_string || std::strstr(text, "type=crs")) return proj_create(ctx, text);
  return proj_create(ctx, (std::string(text) + " +type=crs").c_str());
}

constexpr char kGdalWkt1Prefix[] = "GDALWKT1:";
constexpr char k3dPrefix[] = "3D:";

PJ* create_crs(PJ_CONTEXT* ctx, const char* text) {
  const std::size_t prefix = sizeof(kGdalWkt1Prefix) - 1;
  if (!starts_with(text, kGdalWkt1Prefix)) return create_crs_as_cs2cs(ctx, text);
  text += prefix;
  const bool promote = starts_with(text, k3dPrefix);
  if (promote) text += sizeof(k3dPrefix) - 1;
  const PjPtr parsed(create_crs_as_cs2cs(ctx, text));
  if (!parsed) return nullptr;
  const char* options[] = {"MULTILINE=NO", nullptr};
  const char* wkt = proj_as_wkt(ctx, parsed.get(), PJ_WKT1_GDAL, options);
  if (!wkt) return nullptr;
  PJ* crs = proj_create(ctx, wkt);
  if (!promote || !crs) return crs;
  PJ* promoted = proj_crs_promote_to_3D(ctx, nullptr, crs);
  proj_destroy(crs);
  if (!promoted) return nullptr;
  /* GDAL's unit edit leaves the CRS "unnamed"; keeping the EPSG name would let
     PROJ identify it and bring the area of use back. */
  PJ* renamed = proj_alter_name(ctx, promoted, "unnamed");
  proj_destroy(promoted);
  return renamed;
}

bool crs_has_vertical(PJ* crs) {
  if (!crs) return false;
  const PJ_TYPE type = proj_get_type(crs);
  return type == PJ_TYPE_GEOGRAPHIC_3D_CRS || type == PJ_TYPE_COMPOUND_CRS ||
         type == PJ_TYPE_VERTICAL_CRS;
}

PjPtr crs_get_horizontal_2d(PJ_CONTEXT* ctx, PJ* crs) {
  if (!crs) return nullptr;
  switch (proj_get_type(crs)) {
    case PJ_TYPE_COMPOUND_CRS:
      return PjPtr(proj_crs_get_sub_crs(ctx, crs, 0));
    case PJ_TYPE_GEOGRAPHIC_3D_CRS:
      return PjPtr(proj_crs_demote_to_2D(ctx, nullptr, crs));
    case PJ_TYPE_VERTICAL_CRS:
      return nullptr;
    default:
      return PjPtr(proj_clone(ctx, crs));
  }
}

/* Name and abbreviation of the first axis; empty when there is none. */
std::string first_axis(PJ_CONTEXT* ctx, const PJ* crs) {
  const PjPtr cs(proj_crs_get_coordinate_system(ctx, crs));
  const char* name = nullptr;
  const char* abbreviation = nullptr;
  if (!cs || !proj_cs_get_axis_info(ctx, cs.get(), 0, &name, &abbreviation, nullptr, nullptr,
                                    nullptr, nullptr, nullptr)) {
    return "";
  }
  return std::string(name ? name : "") + "|" + (abbreviation ? abbreviation : "");
}

/* Whether the CRS puts latitude or northing first. PROJ decides, by whether it
   would reorder the axes for display: on a polar CRS both axes point the same
   way, so their directions do not tell. */
bool crs_is_north_east(PJ_CONTEXT* ctx, PJ* crs) {
  const PjPtr horizontal = crs_get_horizontal_2d(ctx, crs);
  if (!horizontal) return false;
  const PjPtr shown(proj_normalize_for_visualization(ctx, horizontal.get()));
  return shown && first_axis(ctx, shown.get()) != first_axis(ctx, horizontal.get());
}

/* cs2cs's is3DCRS. */
bool crs_is_3d(PJ_CONTEXT* ctx, const PJ* crs) {
  switch (proj_get_type(crs)) {
    case PJ_TYPE_COMPOUND_CRS:
    case PJ_TYPE_GEOGRAPHIC_3D_CRS:
      return true;
    case PJ_TYPE_GEODETIC_CRS:
    case PJ_TYPE_PROJECTED_CRS:
    case PJ_TYPE_DERIVED_PROJECTED_CRS: {
      const PjPtr cs(proj_crs_get_coordinate_system(ctx, crs));
      return cs && proj_cs_get_axis_count(ctx, cs.get()) == 3;
    }
    default:
      return false;
  }
}

/* Letters and digits only, case folded, so "WGS84" names "WGS 84". */
std::string name_key(const char* name) {
  std::string key;
  for (const char* p = name ? name : ""; *p != '\0'; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (std::isalnum(c)) key.push_back(static_cast<char>(std::tolower(c)));
  }
  return key;
}

/* cs2cs promotes a 2D CRS given by name when the other side is 3D and the
   database has its 3D version, so "WGS 84 + EGM96 height" to "WGS 84" yields
   an ellipsoidal height. One given by code stays as written. */
void promote_if_named(PJ_CONTEXT* ctx, const char* text, PjPtr* crs, const PJ* other) {
  if (!crs_is_3d(ctx, other) || crs_is_3d(ctx, crs->get())) return;
  if (!proj_get_id_code(crs->get(), 0)) return;
  if (name_key(text) != name_key(proj_get_name(crs->get()))) return;
  PjPtr promoted(proj_crs_promote_to_3D(ctx, nullptr, crs->get()));
  if (promoted && proj_get_id_code(promoted.get(), 0)) *crs = std::move(promoted);
}

/* Whether PROJ answers a vertical-only target for this source with latitude
   first. It leaves x,y in the source CRS, or in the geographic CRS under a
   projected one. */
bool beside_vertical_is_north_east(PJ_CONTEXT* ctx, PJ* src) {
  const PjPtr horizontal = crs_get_horizontal_2d(ctx, src);
  if (!horizontal || proj_get_type(horizontal.get()) != PJ_TYPE_PROJECTED_CRS) {
    return crs_is_north_east(ctx, src);
  }
  const PjPtr base(proj_get_source_crs(ctx, horizontal.get()));
  return crs_is_north_east(ctx, base.get());
}

/* parse_pair: the two CRS exactly as cs2cs would hand them to PROJ. */
bool parse_pair(PJ_CONTEXT* ctx, const char* src, const char* dst, CrsPair* out) {
  out->src.reset(create_crs(ctx, src));
  out->dst.reset(create_crs(ctx, dst));
  if (!out->src || !out->dst) return false;
  promote_if_named(ctx, src, &out->src, out->dst.get());
  promote_if_named(ctx, dst, &out->dst, out->src.get());

  const bool src_vertical = proj_get_type(out->src.get()) == PJ_TYPE_VERTICAL_CRS;
  const bool dst_vertical = proj_get_type(out->dst.get()) == PJ_TYPE_VERTICAL_CRS;
  out->swap_in = crs_is_north_east(ctx, src_vertical ? out->dst.get() : out->src.get());
  out->swap_out = dst_vertical ? beside_vertical_is_north_east(ctx, out->src.get())
                               : crs_is_north_east(ctx, out->dst.get());
  return true;
}

/*
 * complete_pair: give a vertical-only side the horizontal CRS of the other
 * side. PROJ has no operation from EPSG:6695 to EPSG:6667, and cs2cs refuses
 * it; answering is a deliberate extension of ours, for callers to use only
 * where PROJ offers nothing for the pair as written and only with an accurate
 * operation.
 *
 * The other side must carry a height itself. Pairing a 2D source with a
 * vertical target would describe the unknown height as already being in the
 * target, and PROJ would pass it through and call that accurate.
 */
bool complete_pair(PJ_CONTEXT* ctx, const CrsPair& written, CrsPair* out) {
  PJ* const src = written.src.get();
  PJ* const dst = written.dst.get();
  const bool src_vertical = proj_get_type(src) == PJ_TYPE_VERTICAL_CRS;
  const bool dst_vertical = proj_get_type(dst) == PJ_TYPE_VERTICAL_CRS;
  if (src_vertical == dst_vertical) return false;

  PJ* const whole = src_vertical ? dst : src;
  if (!crs_is_3d(ctx, whole)) return false;
  const PjPtr horizontal = crs_get_horizontal_2d(ctx, whole);
  if (!horizontal) return false;
  PjPtr completed(proj_create_compound_crs(ctx, "completed", horizontal.get(),
                                           src_vertical ? src : dst));
  if (!completed) return false;

  PjPtr other(proj_clone(ctx, whole));
  out->src = std::move(src_vertical ? completed : other);
  out->dst = std::move(src_vertical ? other : completed);
  out->swap_in = out->swap_out = crs_is_north_east(ctx, whole);
  return true;
}

void append_json_string(std::string* out, const char* value) {
  out->push_back('"');
  for (const char* p = value ? value : ""; *p != '\0'; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (c == '"' || c == '\\') {
      out->push_back('\\');
      out->push_back(static_cast<char>(c));
    } else if (c < 0x20) {
      char escaped[8];
      std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
      out->append(escaped);
    } else {
      out->push_back(static_cast<char>(c));
    }
  }
  out->push_back('"');
}

void append_grid(std::string* out, bool first, const char* short_name,
                 const char* full_name, const char* package_name,
                 const char* url, int available) {
  if (!first) out->push_back(',');
  out->append("{\"shortName\":");
  append_json_string(out, short_name);
  out->append(",\"fullName\":");
  append_json_string(out, full_name);
  out->append(",\"packageName\":");
  append_json_string(out, package_name);
  out->append(",\"url\":");
  append_json_string(out, url);
  out->append(",\"available\":");
  out->append(available ? "1" : "0");
  out->push_back('}');
}

bool contains(const std::vector<std::string>& names, const char* name) {
  for (const std::string& seen : names) {
    if (seen == name) return true;
  }
  return false;
}

/* PJ_TYPE as a name a caller can group or filter on without knowing PROJ. */
const char* crs_type_name(PJ_TYPE type) {
  switch (type) {
    case PJ_TYPE_GEOGRAPHIC_2D_CRS: return "geographic2d";
    case PJ_TYPE_GEOGRAPHIC_3D_CRS: return "geographic3d";
    case PJ_TYPE_PROJECTED_CRS: return "projected";
    case PJ_TYPE_VERTICAL_CRS: return "vertical";
    case PJ_TYPE_COMPOUND_CRS: return "compound";
    case PJ_TYPE_GEOCENTRIC_CRS: return "geocentric";
    default: return "other";
  }
}

char* duplicate(const std::string& text) {
  char* copy = static_cast<char*>(std::malloc(text.size() + 1));
  if (!copy) return nullptr;
  std::memcpy(copy, text.c_str(), text.size() + 1);
  return copy;
}

std::string basename_of(const char* path) {
  if (!path) return "";
  const char* slash = std::strrchr(path, '/');
  return slash ? slash + 1 : path;
}

/* The file name PROJ opens for a grid, which is also its Manifest key: the
   resolved file when there is one (legacy names map to it through
   grid_alternatives), else the CDN name, else the name in the database. */
std::string grid_file_name(const char* full_name, const char* url,
                           const char* short_name) {
  std::string name = basename_of(full_name);
  if (name.empty() && url && *url) {
    name = basename_of(url);
    const std::size_t query = name.find('?');
    if (query != std::string::npos) name.resize(query);
  }
  if (name.empty() && short_name) name = short_name;
  return name;
}

bool is_catalog_placeholder(const char* full_name) {
  const WrapperState& s = state();
  if (s.catalog_dir.empty() || !full_name) return false;
  const std::string prefix = s.catalog_dir + "/";
  return std::strncmp(full_name, prefix.c_str(), prefix.size()) == 0;
}

ObjListPtr list_operations(PJ_CONTEXT* ctx, PJ* src_crs, PJ* dst_crs,
                           PROJ_GRID_AVAILABILITY_USE use) {
  if (!src_crs || !dst_crs) return nullptr;
  const FactoryContextPtr factory(
      proj_create_operation_factory_context(ctx, nullptr));
  if (!factory) return nullptr;
  proj_operation_factory_context_set_grid_availability_use(ctx, factory.get(),
                                                           use);
  proj_operation_factory_context_set_spatial_criterion(
      ctx, factory.get(), PROJ_SPATIAL_CRITERION_PARTIAL_INTERSECTION);
  proj_operation_factory_context_set_allow_ballpark_transformations(
      ctx, factory.get(), 0);
  return ObjListPtr(proj_create_operations(ctx, src_crs, dst_crs, factory.get()));
}

/*
 * ensure_selection: list the candidates strict mode chooses from.
 *
 * With a catalog these are the operations native PROJ keeps when every grid
 * the Data Origin carries is on disk, so strict picks exactly what cs2cs would
 * pick with the full data set, and an operation over a grid nobody ships (the
 * 1x1 EGM2008 one, say) gives way to the next one as it does natively. Without
 * a catalog, or when the catalog supports no accurate operation, every grid
 * counts, so what is missing is still reported rather than worked around.
 *
 * The CRS are taken as written first, like prepare_operation.
 *
 * Returns 0, or the pw_transform code for the failure.
 */
int ensure_selection(PairState* pair) {
  WrapperState& s = state();
  if (pair->selection.list) return 0;

  int code = 6;
  const auto try_list = [&](PJ_CONTEXT* ctx, PROJ_GRID_AVAILABILITY_USE use) {
    CrsPair crs;
    if (!parse_pair(ctx, pair->src.c_str(), pair->dst.c_str(), &crs)) {
      code = 3;
      return false;
    }
    ObjListPtr list = list_operations(ctx, crs.src.get(), crs.dst.get(), use);
    if (!list || proj_list_get_count(list.get()) <= 0) {
      CrsPair completed;
      if (complete_pair(ctx, crs, &completed)) {
        list = list_operations(ctx, completed.src.get(), completed.dst.get(), use);
      }
    }
    if (!list || proj_list_get_count(list.get()) <= 0) return false;
    StrictSelection& sel = pair->selection;
    sel.ctx = ctx;
    sel.count = proj_list_get_count(list.get());
    sel.list = std::move(list);
    sel.swap_in = crs.swap_in;
    sel.candidates.resize(static_cast<std::size_t>(sel.count));
    return true;
  };

  const bool listed =
      (s.catalog_ctx &&
       try_list(s.catalog_ctx.get(),
                PROJ_GRID_AVAILABILITY_DISCARD_OPERATION_IF_MISSING_GRID)) ||
      try_list(s.ctx.get(), PROJ_GRID_AVAILABILITY_IGNORED);
  return listed ? 0 : code;
}

/* The candidate PROJ would run at (x, y) (JS axis order), or 0 without a
   point or when no candidate's area holds it. */
int strict_index(const StrictSelection& sel, double x, double y, bool has_coord) {
  if (!has_coord || sel.count <= 1) return 0;
  const double sx = sel.swap_in ? y : x;
  const double sy = sel.swap_in ? x : y;
  const int index = proj_get_suggested_operation(
      sel.ctx, sel.list.get(), PJ_FWD, proj_coord(sx, sy, 0.0, HUGE_VAL));
  return (index >= 0 && index < sel.count) ? index : 0;
}

/* Calls visit(short, full, package, url, available, file_name, mounted) for
   each grid of candidate `index`. */
template <typename Visit>
void for_each_strict_grid(const StrictSelection& sel, int index, Visit visit) {
  const PjPtr op(proj_list_get(sel.ctx, sel.list.get(), index));
  if (!op) return;
  const int grid_count = proj_coordoperation_get_grid_used_count(sel.ctx, op.get());
  for (int i = 0; i < grid_count; ++i) {
    const char* short_name = nullptr;
    const char* full_name = nullptr;
    const char* package_name = nullptr;
    const char* url = nullptr;
    int direct_download = 0;
    int open_license = 0;
    int available = 0;
    if (!proj_coordoperation_get_grid_used(sel.ctx, op.get(), i, &short_name,
                                           &full_name, &package_name, &url,
                                           &direct_download, &open_license,
                                           &available)) {
      continue;
    }
    const bool mounted = available && !is_catalog_placeholder(full_name);
    visit(short_name, full_name, package_name, url,
          grid_file_name(full_name, url, short_name), mounted);
  }
}

bool strict_candidate_missing(StrictSelection* sel, int index) {
  signed char& known = sel->candidates[static_cast<std::size_t>(index)].missing;
  if (known < 0) {
    known = 0;
    for_each_strict_grid(*sel, index, [&](const char*, const char*, const char*,
                                          const char*, const std::string&,
                                          bool mounted) {
      if (!mounted) known = 1;
    });
  }
  return known == 1;
}

/* Whether candidate `index` gives a coordinate at (x, y), which it does not
   where its grid holds no data. */
bool strict_candidate_answers(StrictSelection* sel, int index, double x, double y) {
  PJ_CONTEXT* const ctx = state().ctx.get();
  PjPtr& op = sel->candidates[static_cast<std::size_t>(index)].op;
  if (!op) {
    const PjPtr listed(proj_list_get(sel->ctx, sel->list.get(), index));
    const char* text = proj_as_proj_string(sel->ctx, listed.get(), PJ_PROJ_5, nullptr);
    if (text) op.reset(proj_create(ctx, text));
    if (!op) return true;
  }
  const PJ_COORD at = proj_coord(sel->swap_in ? y : x, sel->swap_in ? x : y, 0.0, HUGE_VAL);
  return proj_trans(op.get(), PJ_FWD, at).xyz.x != HUGE_VAL;
}

/*
 * The candidate PROJ would turn to at (x, y) once those in `tried` gave
 * nothing, or -1. PROJ's own function cannot leave a candidate out, so this
 * repeats its rule: best accuracy, then smallest area. It decides only which
 * grids to ask for; proj_trans still picks the operation that runs.
 */
int strict_next_candidate(PairState* pair, const std::vector<int>& tried, double x, double y) {
  PJ_CONTEXT* const ctx = state().ctx.get();
  StrictSelection& sel = pair->selection;
  if (!sel.to_lon_lat) {
    CrsPair crs;
    if (!parse_pair(ctx, pair->src.c_str(), pair->dst.c_str(), &crs)) return -1;
    PjPtr horizontal = crs_get_horizontal_2d(ctx, crs.src.get());
    if (!horizontal) horizontal = crs_get_horizontal_2d(ctx, crs.dst.get());
    const PjPtr wgs84(proj_create(ctx, "OGC:CRS84"));
    if (!horizontal || !wgs84) return -1;
    const PjPtr raw(proj_create_crs_to_crs_from_pj(ctx, horizontal.get(), wgs84.get(),
                                                   nullptr, nullptr));
    if (raw) sel.to_lon_lat.reset(proj_normalize_for_visualization(ctx, raw.get()));
    if (!sel.to_lon_lat) return -1;
  }
  const PJ_COORD at = proj_trans(sel.to_lon_lat.get(), PJ_FWD, proj_coord(x, y, 0.0, HUGE_VAL));

  int best = -1;
  double best_accuracy = 0.0;
  double best_area = 0.0;
  for (int i = 0; i < sel.count; ++i) {
    if (std::find(tried.begin(), tried.end(), i) != tried.end()) continue;
    const PjPtr op(proj_list_get(sel.ctx, sel.list.get(), i));
    double west = 0.0, south = 0.0, east = 0.0, north = 0.0;
    if (!op || !proj_get_area_of_use(sel.ctx, op.get(), &west, &south, &east, &north, nullptr)) {
      continue;
    }
    const bool in_lon = west <= east ? at.xy.x >= west && at.xy.x <= east
                                     : at.xy.x >= west || at.xy.x <= east;
    if (!in_lon || at.xy.y < south || at.xy.y > north) continue;

    const double stated = proj_coordoperation_get_accuracy(sel.ctx, op.get());
    const double accuracy = stated < 0.0 ? HUGE_VAL : stated;
    const double area = (east - west + (west <= east ? 0.0 : 360.0)) * (north - south);
    if (best < 0 || accuracy < best_accuracy ||
        (accuracy == best_accuracy && area < best_area)) {
      best = i;
      best_accuracy = accuracy;
      best_area = area;
    }
  }
  return best;
}

/*
 * strict_wanted: the candidate whose grids must be mounted before PROJ runs at
 * (x, y), or -1 when nothing it could use there is missing.
 *
 * Where the best candidate's grid holds no data, PROJ silently moves on to the
 * next one, twice at most. With that one's grids not mounted it would fail, or
 * settle for a worse one than it would with the whole catalog.
 */
int strict_wanted(PairState* pair, double x, double y, bool has_coord) {
  StrictSelection& sel = pair->selection;
  int index = strict_index(sel, x, y, has_coord);
  if (strict_candidate_missing(&sel, index)) return index;
  if (!has_coord) return -1;

  bool complete = true;
  for (int i = 0; i < sel.count && complete; ++i) complete = !strict_candidate_missing(&sel, i);
  if (complete) return -1;

  constexpr std::size_t kProjRetries = 2;
  std::vector<int> tried;
  while (!strict_candidate_answers(&sel, index, x, y) && tried.size() < kProjRetries) {
    tried.push_back(index);
    index = strict_next_candidate(pair, tried, x, y);
    if (index < 0) return -1;
    if (strict_candidate_missing(&sel, index)) return index;
  }
  return -1;
}

/*
 * strict_check_point: 0 when the operation strict mode wants at (x, y) can run
 * with the mounted grids, else the pw_transform code (5 missing grid, 6 no
 * accurate operation, 3 CRS failure). On 5, last_missing names the grids and
 * the point so a host can fetch them and retry.
 */
int strict_check_point(PairState* pair, double x, double y, bool has_coord) {
  const int code = ensure_selection(pair);
  if (code != 0) return code;
  StrictSelection& sel = pair->selection;
  const int index = strict_wanted(pair, x, y, has_coord);
  if (index < 0) return 0;

  WrapperState& s = state();
  s.last_missing = "{\"x\":";
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "%.17g", has_coord ? x : 0.0);
  s.last_missing += has_coord ? buffer : "null";
  s.last_missing += ",\"y\":";
  std::snprintf(buffer, sizeof(buffer), "%.17g", has_coord ? y : 0.0);
  s.last_missing += has_coord ? buffer : "null";
  s.last_missing += ",\"grids\":[";
  bool first = true;
  for_each_strict_grid(sel, index, [&](const char*, const char*, const char*,
                                       const char*, const std::string& name,
                                       bool mounted) {
    if (mounted) return;
    if (!first) s.last_missing.push_back(',');
    append_json_string(&s.last_missing, name.c_str());
    first = false;
  });
  s.last_missing += "]}";
  return 5;
}

/*
 * prepare_operation: return the pair's operation for this mode, building it on
 * first use. On failure returns null and *out_code holds the pw_transform code.
 *
 * Selection is delegated to proj_create_crs_to_crs_from_pj, which is what
 * cs2cs uses, rather than picked here from proj_create_operations. Hand-rolled
 * selection kept disagreeing with cs2cs on real data, in both directions:
 *
 *   - Asking proj_get_suggested_operation for a list that includes ballpark
 *     hands back the ballpark entry whenever the point falls outside the
 *     accurate operation's declared extent, because a ballpark's extent is the
 *     whole world. EPSG:6667 -> EPSG:6695 at Naha silently passed the height
 *     through: its operation over jp_gsi_gsigeo2011.tif is scoped to
 *     "Japan - onshore mainland" while the grid itself covers Okinawa.
 *   - Simply preferring a non-ballpark candidate instead breaks the opposite
 *     case, where no accurate operation covers the point and ballpark is the
 *     right answer. EPSG:4202 -> EPSG:7844 at Sydney then moved by 130 m.
 *
 * proj_trans resolves this per point: it retries up to three candidates and,
 * when none of their areas match, falls back to the first operation needing no
 * grids (trans.cpp). Reimplementing that is not worth it, and any divergence
 * shows up as wrong coordinates rather than an error.
 *
 * Because PROJ chooses per point, one operation serves every point of the pair.
 *
 * Pipeline differs based on whether either CRS is vertical/compound:
 *   - has vertical: keep the raw op, manual axis swap (this avoids
 *     proj_normalize_for_visualization perturbing vgridshift candidate
 *     selection in PROJ 9.6–9.8).
 *   - no vertical: wrap with proj_normalize_for_visualization so callers
 *     can always pass (lon, lat) regardless of source / target CRS axis
 *     order. This also handles polar CRS (e.g. UPS) where both axes
 *     direction strings are "north" and our crs_is_north_east heuristic
 *     would otherwise misclassify them.
 */
const Operation* prepare_operation(PairState* pair, bool allow_ballpark, int* out_code) {
  Operation& op = allow_ballpark ? pair->ballpark_op : pair->strict_op;
  if (op.pj) return &op;

  PJ_CONTEXT* const ctx = state().ctx.get();
  CrsPair crs;
  if (!parse_pair(ctx, pair->src.c_str(), pair->dst.c_str(), &crs)) {
    *out_code = 3;
    return nullptr;
  }

  const char* accurate_only[] = {"ALLOW_BALLPARK=NO", nullptr};
  PjPtr raw(proj_create_crs_to_crs_from_pj(ctx, crs.src.get(), crs.dst.get(), nullptr,
                                           allow_ballpark ? nullptr : accurate_only));
  if (!raw) {
    CrsPair completed;
    if (complete_pair(ctx, crs, &completed)) {
      raw.reset(proj_create_crs_to_crs_from_pj(ctx, completed.src.get(), completed.dst.get(),
                                               nullptr, accurate_only));
      crs = std::move(completed);
    }
  }
  if (!raw) {
    *out_code = 3;
    return nullptr;
  }

  if (crs_has_vertical(crs.src.get()) || crs_has_vertical(crs.dst.get())) {
    op.swap_in = crs.swap_in;
    op.swap_out = crs.swap_out;
  } else {
    raw.reset(proj_normalize_for_visualization(ctx, raw.get()));
    if (!raw) {
      *out_code = 3;
      return nullptr;
    }
  }
  op.pj = std::move(raw);
  return &op;
}

/* A pw_transform code; 0 leaves the result in x, y, z. */
int transform_point(PairState* pair, bool allow_ballpark, double* x, double* y, double* z) {
  /* PROJ drops candidates whose grids are not mounted and quietly runs a less
     accurate one, so strict checks the point against what it would run with
     the whole catalog present (5 means: fetch last_missing and retry). It comes
     before building the operation, which fails outright, and looks like a bad
     CRS, when every candidate needs an unmounted grid. */
  int code = 3;
  if (!allow_ballpark) {
    code = strict_check_point(pair, *x, *y, true);
    if (code != 0) return code;
  }
  const Operation* op = prepare_operation(pair, allow_ballpark, &code);
  if (!op) return code;

  const PJ_COORD result = proj_trans(
      op->pj.get(), PJ_FWD,
      proj_coord(op->swap_in ? *y : *x, op->swap_in ? *x : *y, z ? *z : 0.0, HUGE_VAL));
  /* HUGE_VAL is the failure signal, as in cs2cs. errno is not: when a candidate
     fails and proj_trans goes on to answer with a fallback, it stays set. */
  if (result.xyz.x == HUGE_VAL) return 4;

  *x = op->swap_out ? result.xyz.y : result.xyz.x;
  *y = op->swap_out ? result.xyz.x : result.xyz.y;
  if (z) *z = result.xyz.z;
  return 0;
}

}  // namespace

int pw_init(const char* data_dir) {
  WrapperState& s = state();
  if (s.ctx) return 0;

  s.ctx.reset(proj_context_create());
  if (!s.ctx) return 1;

  s.data_dir = data_dir ? data_dir : "";
  if (!apply_data_dir(s.ctx.get(), s.data_dir)) {
    s.ctx.reset();
    return 2;
  }
  return 0;
}

char* pw_grids_needed(const char* src, const char* dst, double x, double y,
                      int* out_status) {
  if (!out_status) return nullptr;
  *out_status = -1;
  if (!src || !dst || !state().ctx) return nullptr;

  PairState& pair = pair_state(src, dst);
  const int code = ensure_selection(&pair);
  if (code != 0) {
    *out_status = code == 6 ? -3 : -2;
    return nullptr;
  }

  const bool has_coord = !std::isnan(x) && !std::isnan(y);
  std::vector<std::string> seen;
  std::string json = "[";
  for_each_strict_grid(
      pair.selection, strict_index(pair.selection, x, y, has_coord),
      [&](const char* short_name, const char* full_name, const char* package_name,
          const char* url, const std::string& name, bool mounted) {
        if (!short_name || contains(seen, short_name)) return;
        append_grid(&json, seen.empty(), short_name, mounted ? full_name : name.c_str(),
                    package_name, url, mounted ? 1 : 0);
        seen.emplace_back(short_name);
      });
  json.push_back(']');

  char* result = duplicate(json);
  if (!result) return nullptr;
  *out_status = 0;
  return result;
}

/*
 * pw_describe: report the operation a transform would actually use, so callers
 * can show accuracy and grid requirements without running a transform and
 * without a second guess at operation selection. It resolves through the same
 * cache as pw_transform, so what it describes is what the next call runs.
 */
char* pw_describe(const char* src, const char* dst, double x, double y,
                  int allow_ballpark, int* out_status) {
  if (!out_status) return nullptr;
  *out_status = -1;
  if (!src || !dst) return nullptr;

  WrapperState& s = state();
  if (!s.ctx) return nullptr;

  /* Run the point through, then ask PROJ which operation it actually used.
     prepare_operation hands back a crs_to_crs object, which is a container of
     alternatives rather than a coordinate operation: asking it for a name or
     an accuracy yields nothing. Only after a transform does PROJ know which
     alternative applied at this point, which is also the honest answer to
     "what would a transform here do". */
  PairState& pair = pair_state(src, dst);
  if (!std::isnan(x) && !std::isnan(y)) {
    double px = x;
    double py = y;
    double pz = 0.0;
    const int code = transform_point(&pair, allow_ballpark != 0, &px, &py, &pz);
    if (code != 0 && code != 4) {
      *out_status = -2;
      return nullptr;
    }
  }
  int code = 0;
  const Operation* op = prepare_operation(&pair, allow_ballpark != 0, &code);
  if (!op) {
    *out_status = -2;
    return nullptr;
  }

  const PjPtr used(proj_trans_get_last_used_operation(op->pj.get()));
  PJ* described = used ? used.get() : op->pj.get();

  const char* name = proj_get_name(described);
  const double accuracy = proj_coordoperation_get_accuracy(s.ctx.get(), described);
  const int ballpark =
      proj_coordoperation_has_ballpark_transformation(s.ctx.get(), described);

  std::string json = "{\"name\":";
  append_json_string(&json, name ? name : "");
  json += ",\"accuracy\":";
  if (accuracy < 0.0) {
    json += "null";
  } else {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.6g", accuracy);
    json += buffer;
  }
  json += ",\"ballpark\":";
  json += (ballpark == 1) ? "true" : "false";
  json += ",\"grids\":";

  /* Reuse the enumeration so the grid shape matches pw_grids_needed exactly;
     a caller comparing the two should never see two spellings of one grid. */
  int grid_status = 0;
  char* grids = pw_grids_needed(src, dst, x, y, &grid_status);
  if (grids && grid_status == 0) {
    json += grids;
  } else {
    json += "[]";
  }
  std::free(grids);
  json.push_back('}');

  char* result = duplicate(json);
  if (!result) return nullptr;
  *out_status = 0;
  return result;
}

/* Bit flags for pw_list_crs's `kinds`; see src/proj_wasm.h. */
enum {
  kCrsHorizontal = 1,
  kCrsVertical = 2,
  kCrsThreeDimensional = 4,
};

/*
 * Names that mean "we could not identify the datum". PROJ carries them so the
 * database is complete; offering them to someone choosing a CRS is noise.
 */
bool is_unidentified_datum(const char* name) {
  if (!name) return true;
  return std::strncmp(name, "Unknown datum", 13) == 0 ||
         std::strncmp(name, "Unspecified datum", 17) == 0;
}

bool authority_allowed(const char* auth_name, const std::string& allowed) {
  if (allowed.empty()) return true;
  if (!auth_name) return false;
  /* Comma-separated, matched whole: "EPSG" must not match "EPSG_HISTORIC". */
  const std::string needle = std::string(",") + auth_name + ",";
  const std::string haystack = "," + allowed + ",";
  return haystack.find(needle) != std::string::npos;
}

char* pw_list_crs(double lon, double lat, int kinds, const char* authorities,
                  int* out_status) {
  if (!out_status) return nullptr;
  *out_status = -1;
  if (std::isnan(lon) || std::isnan(lat)) return nullptr;

  WrapperState& s = state();
  if (!s.ctx) return nullptr;

  std::vector<PJ_TYPE> types;
  if (kinds & kCrsHorizontal) {
    types.push_back(PJ_TYPE_GEOGRAPHIC_2D_CRS);
    types.push_back(PJ_TYPE_PROJECTED_CRS);
  }
  if (kinds & kCrsVertical) {
    types.push_back(PJ_TYPE_VERTICAL_CRS);
  }
  if (kinds & kCrsThreeDimensional) {
    types.push_back(PJ_TYPE_GEOGRAPHIC_3D_CRS);
    types.push_back(PJ_TYPE_COMPOUND_CRS);
  }
  if (types.empty()) return nullptr;

  PROJ_CRS_LIST_PARAMETERS* params = proj_get_crs_list_parameters_create();
  if (!params) {
    *out_status = -2;
    return nullptr;
  }
  params->types = types.data();
  params->typesCount = types.size();
  params->allow_deprecated = 0;
  /* A degenerate bounding box is the point itself; "area contains the box"
     then means "area contains the point", which is the question being asked. */
  params->bbox_valid = 1;
  params->west_lon_degree = lon;
  params->east_lon_degree = lon;
  params->south_lat_degree = lat;
  params->north_lat_degree = lat;
  params->crs_area_of_use_contains_bbox = 1;

  int count = 0;
  PROJ_CRS_INFO** list =
      proj_get_crs_info_list_from_database(s.ctx.get(), nullptr, params, &count);
  proj_get_crs_list_parameters_destroy(params);
  if (!list) {
    *out_status = -2;
    return nullptr;
  }

  const std::string allowed = authorities ? authorities : "";
  std::string json = "[";
  bool first = true;

  for (int i = 0; i < count; ++i) {
    const PROJ_CRS_INFO* info = list[i];
    if (!info || !info->auth_name || !info->code) continue;
    if (!authority_allowed(info->auth_name, allowed)) continue;
    if (is_unidentified_datum(info->name)) continue;

    if (!first) json.push_back(',');
    first = false;

    json += "{\"id\":";
    append_json_string(&json, (std::string(info->auth_name) + ":" + info->code).c_str());
    json += ",\"authority\":";
    append_json_string(&json, info->auth_name);
    json += ",\"code\":";
    append_json_string(&json, info->code);
    json += ",\"name\":";
    append_json_string(&json, info->name ? info->name : "");
    json += ",\"type\":";
    append_json_string(&json, crs_type_name(info->type));
    json += ",\"areaName\":";
    append_json_string(&json, info->area_name ? info->area_name : "");
    json += ",\"areaSquareDegrees\":";
    if (info->bbox_valid) {
      /* An area crossing the antimeridian is stored with east < west, so a
         plain subtraction makes a world-wide CRS look like the most local one
         available and sorts it to the top of a chooser. */
      double width = info->east_lon_degree - info->west_lon_degree;
      if (width < 0.0) width += 360.0;
      const double height = info->north_lat_degree - info->south_lat_degree;
      char buffer[64];
      std::snprintf(buffer, sizeof(buffer), "%.6g", std::fabs(width * height));
      json += buffer;
    } else {
      json += "null";
    }
    json.push_back('}');
  }

  proj_crs_info_list_destroy(list);
  json.push_back(']');

  char* result = duplicate(json);
  if (!result) return nullptr;
  *out_status = 0;
  return result;
}

int pw_missing_grids(const char* src, const char* dst, const double* xyz, int count) {
  if (!src || !dst || count < 0 || (count > 0 && !xyz)) return 2;
  if (!state().ctx) return 3;

  PairState& pair = pair_state(src, dst);
  if (count == 0) return strict_check_point(&pair, 0.0, 0.0, false);
  for (int i = 0; i < count; ++i) {
    const double* point = xyz + static_cast<std::ptrdiff_t>(i) * 3;
    const int code = strict_check_point(&pair, point[0], point[1], true);
    if (code != 0) return code;
  }
  return 0;
}

int pw_set_grid_catalog(const char* dir, const char* names) {
  WrapperState& s = state();
  if (!dir || !names) return -1;
  if (!s.ctx) return -2;

  /* Empty files are enough: PROJ only checks that a grid opens when it lists
     operations, and this context is never used to transform. */
  mkdir(dir, 0755);
  for (const char* p = names; *p != '\0';) {
    const char* end = std::strchr(p, '\n');
    const std::size_t length = end ? static_cast<std::size_t>(end - p) : std::strlen(p);
    const std::string name(p, length);
    if (!name.empty() && name.find('/') == std::string::npos) {
      const std::string path = std::string(dir) + "/" + name;
      if (std::FILE* file = std::fopen(path.c_str(), "ab")) std::fclose(file);
    }
    if (!end) break;
    p = end + 1;
  }

  s.pairs.clear();
  s.catalog_dir = dir;
  s.catalog_ctx.reset(proj_context_create());
  if (!s.catalog_ctx) return -2;
  apply_catalog_dir(s.catalog_ctx.get());
  return 0;
}

const char* pw_last_missing(void) { return state().last_missing.c_str(); }

int pw_refresh_after_grid_write(void) {
  WrapperState& s = state();
  if (!s.ctx) return -1;

  /* Drop the operations first: they predate the writes and would otherwise
     keep running pipelines built without the new grids, and they must not
     outlive the context they belong to. */
  s.pairs.clear();

  /* Recreate the whole context so every PROJ-side cache (database grid info,
     network chunk cache, internal proj.db query cache) is dropped. Phase 0
     testing showed proj_grid_cache_clear alone does NOT invalidate
     DatabaseContext::Private::cacheGridInfo_ (factory.cpp:3436,3552). */
  s.ctx.reset(proj_context_create());
  if (!s.ctx) return -2;

  apply_data_dir(s.ctx.get(), s.data_dir);
  if (s.catalog_ctx) {
    s.catalog_ctx.reset(proj_context_create());
    if (!s.catalog_ctx) return -2;
    apply_catalog_dir(s.catalog_ctx.get());
  }
  return 0;
}

int pw_transform(const char* src, const char* dst, int allow_ballpark, double* x,
                 double* y, double* z) {
  if (!src || !dst || !x || !y) return 2;
  if (!state().ctx) return 3;
  return transform_point(&pair_state(src, dst), allow_ballpark != 0, x, y, z);
}

int pw_transform_many(const char* src, const char* dst, int allow_ballpark,
                      double* xyz, int count) {
  if (!src || !dst || !xyz || count < 0) return -2;
  if (!state().ctx) return -3;

  PairState& pair = pair_state(src, dst);
  for (int i = 0; i < count; ++i) {
    double* point = xyz + static_cast<std::ptrdiff_t>(i) * 3;
    const int code =
        transform_point(&pair, allow_ballpark != 0, point, point + 1, point + 2);
    if (code == 0) continue;
    /* Code 4 is the only failure produced by this point's coordinate; the
       others describe the CRS pair, so they keep their pw_transform meaning. */
    return code == 4 ? i : -code;
  }
  return -1;
}
