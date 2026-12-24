/*
 * Compares the wrapper with the real cs2cs binary on CRS pairs drawn at random
 * from proj.db, in every text form a caller may pass a CRS in.
 *
 * Usage: cs2cs_parity <cs2cs> <data_dir> <pairs> <seed> [--lazy]
 *                     [--near <lon,lat>] [--cases <file>]
 *
 * By default every grid is on disk and ballpark is allowed, which is cs2cs's
 * own situation. --lazy is the browser's: only proj.db to begin with, a catalog
 * naming the grids, strict transforms, and each grid put in place when the
 * wrapper asks for it. cs2cs always has every grid.
 *
 * --near keeps to CRS whose area of use holds the point.
 *
 * --cases writes each pair, its inputs and what cs2cs answered, so
 * wasm-parity.mjs can put the same question to the wasm module.
 */
#include <proj.h>
#include <proj_wasm.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct PjDeleter {
  void operator()(PJ* p) const { proj_destroy(p); }
};
using PjPtr = std::unique_ptr<PJ, PjDeleter>;

struct Crs {
  std::string id;
  double west, south, east, north;
};

struct Xyz {
  double x = 0, y = 0, z = 0;
};

struct Answer {
  bool ok = false;
  Xyz at;
};

constexpr int kPointsPerPair = 12;

PJ_CONTEXT* ctx = nullptr;

PjPtr horizontal_of(const std::string& text) {
  PjPtr crs(proj_create(ctx, text.c_str()));
  if (crs && proj_get_type(crs.get()) == PJ_TYPE_COMPOUND_CRS) {
    crs.reset(proj_crs_get_sub_crs(ctx, crs.get(), 0));
  }
  if (!crs || proj_get_type(crs.get()) == PJ_TYPE_VERTICAL_CRS) return nullptr;
  return PjPtr(proj_crs_demote_to_2D(ctx, nullptr, crs.get()));
}

/*
 * How one CRS orders and scales its axes. cs2cs reads and writes authority
 * order, and prints a geographic CRS in degrees whatever its unit (it reads the
 * CRS's own unit); the wrapper uses lon,lat or easting,northing in the unit of
 * the CRS both ways.
 */
class Axes {
 public:
  explicit Axes(const std::string& text) {
    const PjPtr horizontal = horizontal_of(text);
    const PjPtr lonlat(proj_create(ctx, "OGC:CRS84"));
    if (!horizontal || !lonlat) return;
    authority_.reset(proj_create_crs_to_crs_from_pj(ctx, lonlat.get(), horizontal.get(),
                                                    nullptr, nullptr));
    if (authority_) visual_.reset(proj_normalize_for_visualization(ctx, authority_.get()));

    const PjPtr crs(proj_create(ctx, text.c_str()));
    const PJ_TYPE type = crs ? proj_get_type(crs.get()) : PJ_TYPE_UNKNOWN;
    if (type != PJ_TYPE_GEOGRAPHIC_2D_CRS && type != PJ_TYPE_GEOGRAPHIC_3D_CRS) return;
    const PjPtr cs(proj_crs_get_coordinate_system(ctx, crs.get()));
    double radians = 0;
    if (cs && proj_cs_get_axis_info(ctx, cs.get(), 0, nullptr, nullptr, nullptr, &radians,
                                    nullptr, nullptr, nullptr)) {
      degrees_ = radians * 180.0 / M_PI;
      if (std::fabs(degrees_ - 1.0) < 1e-12) degrees_ = 1.0;
    }
  }

  bool place(double lon, double lat, Xyz* visual, bool* swapped) const {
    if (!visual_) return false;
    const PJ_COORD in = proj_coord(lon, lat, 0, HUGE_VAL);
    const PJ_COORD a = proj_trans(authority_.get(), PJ_FWD, in);
    const PJ_COORD v = proj_trans(visual_.get(), PJ_FWD, in);
    if (!std::isfinite(a.xyz.x) || !std::isfinite(v.xyz.x)) return false;
    *visual = {v.xyz.x, v.xyz.y, 0};
    *swapped = a.xyz.x == v.xyz.y && a.xyz.y == v.xyz.x && a.xyz.x != a.xyz.y;
    return true;
  }

  double degrees() const { return degrees_; }

 private:
  PjPtr authority_, visual_;
  double degrees_ = 1.0;
};

/* The CRS PROJ leaves x,y in when the target is vertical-only: the source, or
   the geographic CRS under a projected one. */
std::string beside_vertical(const std::string& src) {
  const PjPtr horizontal = horizontal_of(src);
  if (!horizontal || proj_get_type(horizontal.get()) != PJ_TYPE_PROJECTED_CRS) return src;
  const PjPtr base(proj_get_source_crs(ctx, horizontal.get()));
  const char* wkt = base ? proj_as_wkt(ctx, base.get(), PJ_WKT2_2019, nullptr) : nullptr;
  return wkt ? wkt : src;
}

/* Which operation cs2cs ran at each point: true where it was a ballpark. */
class Operation {
 public:
  Operation(const std::string& src, const std::string& dst)
      : op_(proj_create_crs_to_crs(ctx, src.c_str(), dst.c_str(), nullptr)) {}

  bool ballpark_at(const Xyz& authority) const {
    if (!op_) return false;
    proj_trans(op_.get(), PJ_FWD, proj_coord(authority.x, authority.y, authority.z, HUGE_VAL));
    const PjPtr used(proj_trans_get_last_used_operation(op_.get()));
    return used && proj_coordoperation_has_ballpark_transformation(ctx, used.get());
  }

 private:
  PjPtr op_;
};

std::string quoted(const std::string& text) {
  std::string out = "'";
  for (const char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return out + "'";
}

std::vector<Answer> run_cs2cs(const std::string& cs2cs, const std::string& src,
                              const std::string& dst, const std::vector<Xyz>& inputs) {
  char path[] = "/tmp/cs2cs-parity-XXXXXX";
  const int fd = mkstemp(path);
  std::FILE* file = fdopen(fd, "w");
  for (const Xyz& p : inputs) std::fprintf(file, "%.15f %.15f %.15f\n", p.x, p.y, p.z);
  std::fclose(file);

  const std::string command = quoted(cs2cs) + " -f %.12f " + quoted(src) + " +to " +
                              quoted(dst) + " < " + path + " 2>/dev/null";
  std::vector<Answer> answers;
  std::FILE* pipe = popen(command.c_str(), "r");
  char line[1024];
  while (std::fgets(line, sizeof(line), pipe)) {
    Answer a;
    a.ok = line[0] != '*' &&
           std::sscanf(line, "%lf %lf %lf", &a.at.x, &a.at.y, &a.at.z) == 3;
    answers.push_back(a);
  }
  pclose(pipe);
  unlink(path);
  answers.resize(inputs.size());
  return answers;
}

// Text forms of one CRS. The id comes first; a form PROJ cannot express, or
// that names a different CRS type once read back, is left out.
std::vector<std::pair<const char*, std::string>> forms_of(const std::string& id) {
  std::vector<std::pair<const char*, std::string>> forms{{"id", id}};
  const PjPtr crs(proj_create(ctx, id.c_str()));
  if (!crs) return forms;
  const char* one_line[] = {"MULTILINE=NO", nullptr};
  const auto add = [&](const char* name, const char* text) {
    if (text) forms.emplace_back(name, text);
  };
  add("wkt1", proj_as_wkt(ctx, crs.get(), PJ_WKT1_GDAL, one_line));
  add("wkt2", proj_as_wkt(ctx, crs.get(), PJ_WKT2_2019, one_line));
  add("projjson", proj_as_projjson(ctx, crs.get(), one_line));
  if (const char* proj4 = proj_as_proj_string(ctx, crs.get(), PJ_PROJ_4, nullptr)) {
    std::string text = proj4;
    const std::size_t type = text.find(" +type=crs");
    if (type != std::string::npos) text.erase(type);
    if (text.find("+proj=") != std::string::npos) forms.emplace_back("proj4", text);
  }
  return forms;
}

std::string readable(const std::string& text) {
  return text.size() > 90 ? text.substr(0, 90) + "..." : text;
}

/* The browser's grid store: proj.db alone, then whatever strict asks for. */
class LazyGrids {
 public:
  explicit LazyGrids(const std::string& full) : full_(fs::absolute(full)) {
    char path[] = "/tmp/cs2cs-parity-lazy-XXXXXX";
    root_ = mkdtemp(path);
    fs::create_directory(root_ / "data");
    fs::create_symlink(full_ / "proj.db", root_ / "data" / "proj.db");
    for (const auto& entry : fs::directory_iterator(full_)) {
      const std::string name = entry.path().filename().string();
      if (name != "proj.db") names_ += name + "\n";
    }
  }
  ~LazyGrids() { fs::remove_all(root_); }

  std::string data_dir() const { return (root_ / "data").string(); }
  void announce() const { pw_set_grid_catalog((root_ / "catalog").c_str(), names_.c_str()); }

  int transform(const std::string& src, const std::string& dst, Xyz* p) const {
    while (true) {
      const int code = pw_transform(src.c_str(), dst.c_str(), 0, &p->x, &p->y, &p->z);
      if (code != 5 || !fetch(pw_last_missing())) return code;
      pw_refresh_after_grid_write();
    }
  }

 private:
  bool fetch(const std::string& json) const {
    bool added = false;
    std::size_t at = json.find("\"grids\":[") + 9;
    while ((at = json.find('"', at)) != std::string::npos) {
      const std::size_t end = json.find('"', at + 1);
      const std::string name = json.substr(at + 1, end - at - 1);
      at = end + 1;
      if (!fs::exists(full_ / name) || fs::exists(root_ / "data" / name)) continue;
      fs::create_symlink(full_ / name, root_ / "data" / name);
      added = true;
    }
    return added;
  }

  fs::path full_, root_;
  std::string names_;
};

/* PROJ ranks the RAF09 and RAF18 operations to these heights equal, so which one
   a build runs is chance (docs/adr/0004). */
bool is_known_tie(const PROJ_CRS_INFO& crs) {
  return std::strcmp(crs.auth_name, "IGNF") == 0 &&
         (std::strstr(crs.code, "IGN69") || std::strstr(crs.name, "IGN 1969"));
}

bool close(double got, double want) {
  // cs2cs prints 12 decimals of a value parsed from 15.
  return std::fabs(got - want) <= 1e-9 * std::max(1.0, std::fabs(want));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 5) {
    std::fprintf(stderr, "usage: %s <cs2cs> <data_dir> <pairs> <seed> [--lazy] [--near <lon,lat>] [--cases <file>]\n", argv[0]);
    return 2;
  }
  const std::string cs2cs = argv[1];
  const char* data_dir = argv[2];
  const int pairs = std::atoi(argv[3]);
  std::mt19937_64 rng(std::strtoull(argv[4], nullptr, 10));
  std::FILE* cases = nullptr;
  std::unique_ptr<LazyGrids> lazy;
  double near_lon = NAN, near_lat = NAN;
  for (int i = 5; i < argc; ++i) {
    if (std::strcmp(argv[i], "--lazy") == 0) lazy = std::make_unique<LazyGrids>(data_dir);
    if (std::strcmp(argv[i], "--near") == 0 && i + 1 < argc) std::sscanf(argv[++i], "%lf,%lf", &near_lon, &near_lat);
    if (std::strcmp(argv[i], "--cases") == 0 && i + 1 < argc) cases = std::fopen(argv[++i], "w");
  }

  unsetenv("PROJ_LIB");
  setenv("PROJ_DATA", data_dir, 1);
  ctx = proj_context_create();
  proj_log_level(ctx, PJ_LOG_NONE);
  if (pw_init(lazy ? lazy->data_dir().c_str() : data_dir) != 0) return 2;
  if (lazy) lazy->announce();

  std::map<PJ_TYPE, std::vector<Crs>> by_type;
  int count = 0;
  PROJ_CRS_INFO** list = proj_get_crs_info_list_from_database(ctx, nullptr, nullptr, &count);
  for (int i = 0; i < count; ++i) {
    const PROJ_CRS_INFO* c = list[i];
    if (!c->bbox_valid || c->deprecated || c->east_lon_degree < c->west_lon_degree) continue;
    if (is_known_tie(*c)) continue;
    if (!std::isnan(near_lon) && (near_lon < c->west_lon_degree || near_lon > c->east_lon_degree ||
                                  near_lat < c->south_lat_degree || near_lat > c->north_lat_degree)) {
      continue;
    }
    by_type[c->type].push_back({std::string(c->auth_name) + ":" + c->code, c->west_lon_degree,
                                c->south_lat_degree, c->east_lon_degree, c->north_lat_degree});
  }
  proj_crs_info_list_destroy(list);

  const PJ_TYPE types[] = {PJ_TYPE_GEOGRAPHIC_2D_CRS, PJ_TYPE_GEOGRAPHIC_3D_CRS,
                           PJ_TYPE_PROJECTED_CRS, PJ_TYPE_COMPOUND_CRS, PJ_TYPE_VERTICAL_CRS};
  const auto pick = [&](const std::vector<Crs>& v) -> const Crs& { return v[rng() % v.size()]; };
  const auto unit = [&] { return std::uniform_real_distribution<double>(0, 1)(rng); };

  std::map<std::string, int> tally;
  int points = 0;
  int wrong = 0;
  for (int done = 0; done < pairs;) {
    const PJ_TYPE src_type = types[rng() % 4];
    const PJ_TYPE dst_type = types[rng() % 5];
    const Crs& a = pick(by_type[src_type]);
    const Crs* b = nullptr;
    double west = 0, south = 0, east = 0, north = 0;
    for (int tries = 0; tries < 400 && !b; ++tries) {
      const Crs& c = pick(by_type[dst_type]);
      west = std::max(a.west, c.west);
      east = std::min(a.east, c.east);
      south = std::max(a.south, c.south);
      north = std::min(a.north, c.north);
      if (west < east && south < north && c.id != a.id) b = &c;
    }
    if (!b) continue;
    ++done;

    // Half the pairs by id; the rest in another form on both sides.
    const auto src_forms = forms_of(a.id);
    const auto dst_forms = forms_of(b->id);
    const bool by_id = rng() % 2 == 0;
    const auto& src = src_forms[by_id ? 0 : rng() % src_forms.size()];
    const auto& dst = dst_forms[by_id ? 0 : rng() % dst_forms.size()];

    // PROJ reads a proj4 string as a CRS only with +type=crs, and that is what
    // says how its axes run.
    const auto as_crs = [](const std::string& text) {
      return text.compare(0, 6, "+proj=") == 0 ? text + " +type=crs" : text;
    };
    const bool vertical_dst = dst_type == PJ_TYPE_VERTICAL_CRS;
    const Axes from(as_crs(src.second));
    const Axes to(vertical_dst ? beside_vertical(as_crs(src.second)) : as_crs(dst.second));

    std::vector<Xyz> visual, authority;
    std::vector<bool> swap_out;
    for (int k = 0; k < kPointsPerPair; ++k) {
      // A tenth beyond the shared area on each side reaches PROJ's fallbacks.
      const double lon = west + (east - west) * (unit() * 1.2 - 0.1);
      const double lat = south + (north - south) * (unit() * 1.2 - 0.1);
      const double z = std::floor(unit() * 200);
      if (std::fabs(lat) > 89.9 || std::fabs(lon) > 180) continue;
      Xyz in, ignored;
      bool swap_in = false, swap = false;
      if (!from.place(lon, lat, &in, &swap_in) || !to.place(lon, lat, &ignored, &swap)) continue;
      in.z = z;
      visual.push_back(in);
      authority.push_back(swap_in ? Xyz{in.y, in.x, z} : in);
      swap_out.push_back(swap);
    }
    if (visual.empty()) continue;

    const std::vector<Answer> wants = run_cs2cs(cs2cs, src.second, dst.second, authority);
    const Operation operation(src.second, dst.second);
    for (std::size_t i = 0; i < visual.size(); ++i) {
      ++points;
      Answer want = wants[i];
      if (swap_out[i]) std::swap(want.at.x, want.at.y);
      if (!vertical_dst) {
        want.at.x /= to.degrees();
        want.at.y /= to.degrees();
      }
      Xyz got = visual[i];
      const int code = lazy ? lazy->transform(src.second, dst.second, &got)
                            : pw_transform(src.second.c_str(), dst.second.c_str(), 1, &got.x,
                                           &got.y, &got.z);

      std::string verdict;
      if (!want.ok && code != 0) verdict = "same: both refuse";
      else if (!want.ok) verdict = "DIFF: only the wrapper answers";
      else if (code != 0) verdict = "DIFF: only cs2cs answers, wrapper code " + std::to_string(code);
      else if (close(got.x, want.at.x) && close(got.y, want.at.y))
        verdict = std::fabs(got.z - want.at.z) <= 1e-6 ? "same: equal" : "DIFF: z";
      else
        verdict = close(got.x, want.at.y) && close(got.y, want.at.x) ? "DIFF: x,y swapped" : "DIFF: x,y";

      if (lazy && verdict.compare(0, 4, "DIFF") == 0 && want.ok &&
          operation.ballpark_at(authority[i])) {
        verdict = code == 0 ? "same: strict answers accurately where cs2cs approximates"
                            : "same: strict refuses what cs2cs approximates";
      }
      if (!want.ok && code == 0) {
        int status = 0;
        char* json = pw_describe(src.second.c_str(), dst.second.c_str(), visual[i].x, visual[i].y,
                                 lazy ? 0 : 1, &status);
        if (json && std::strstr(json, "\"ballpark\":false")) {
          verdict = "same: accurate operation cs2cs does not offer";
        }
        std::free(json);
      }
      if (verdict.compare(0, 4, "DIFF") == 0) {
        ++wrong;
        verdict += std::string(" [") + src.first + "->" + dst.first + "]";
        std::printf("%s | %s %s -> %s %s at %.8f %.8f %.0f | cs2cs %.10g %.10g %.6g | wrapper %.10g %.10g %.6g\n",
                    verdict.c_str(), a.id.c_str(), readable(src.second).c_str(), b->id.c_str(),
                    readable(dst.second).c_str(), visual[i].x, visual[i].y, visual[i].z, want.at.x,
                    want.at.y, want.at.z, got.x, got.y, got.z);
      }
      ++tally[verdict];
      if (cases) {
        std::fprintf(cases, "%s\t%s\t%.17g\t%.17g\t%.17g\t%d\t%.17g\t%.17g\t%.17g\n",
                     src.second.c_str(), dst.second.c_str(), visual[i].x, visual[i].y,
                     visual[i].z, want.ok ? 1 : 0, want.at.x, want.at.y, want.at.z);
      }
    }
  }
  if (cases) std::fclose(cases);

  for (const auto& [name, n] : tally) std::printf("TALLY %7d  %s\n", n, name.c_str());
  std::printf("TALLY %7d  points, %d pairs, %d differ\n", points, pairs, wrong);
  return wrong == 0 ? 0 : 1;
}
