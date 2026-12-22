// D5 benchmark: Lodestone vs hnswlib vs FAISS on SIFT1M (phase 4.2, 4.3).
//
// One system per process, so peak RSS and build time belong to that system
// alone. scripts/d5-bench.sh runs every system 3 times and aggregates.
//
//   ann_bench <system> <sift_dir> [flags]
//
//   lodestone        index-only build (VectorTable + HnswGraph, no WAL), search
//                    through HnswTopK on a fresh snapshot per query
//   lodestone-store  the library API: durable Store::Insert of every vector
//                    (one fdatasync each, ADR-010), Close, reopen from the index
//                    file, then Store::Search. D5 is read from this row.
//   hnswlib          hnswlib::HierarchicalNSW<float>, L2Space
//   faiss-hnsw       faiss::IndexHNSWFlat
//   faiss-flat       faiss::IndexFlatL2, the exact reference (one row, no ef)
//
// Flags: --n N  --queries Q  --m 16  --efc 200  --ef 10,16,...  --work DIR
//        --out FILE (CSV rows appended)  --run R (label for the CSV)
//        --reuse DIR (lodestone-store and hnswlib: build into DIR once and keep
//                     it; later runs open it instead of rebuilding, so
//                     search-side experiments cost seconds, not 17 minutes)
//
// The FAISS rows exist only if FAISS was found at configure time.
//
// Every system: single thread for build and search (FAISS OpenMP set to 1),
// same M and ef_construction, ids 0..n-1, k = 10, recall@10 against the
// published ground truth (n = 1M) or an exact scan (smaller n). Per ef: 200
// warm-up queries, then each query timed alone (batch of 1). FAISS also gets a
// batched row (all queries in one search call, still one thread), because its
// per-call setup is part of the batch-1 number.
#ifdef LODESTONE_HAVE_FAISS
#include <omp.h>
#endif
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef LODESTONE_HAVE_FAISS
#include <faiss/IndexFlat.h>
#include <faiss/IndexHNSW.h>
#include <faiss/index_io.h>
#include <faiss/Index.h>
#endif
#include <hnswlib/hnswlib.h>

#include "lodestone/distance.h"
#include "lodestone/exact_index.h"
#include "lodestone/store.h"
#include "vector_table.h"

namespace fs = std::filesystem;
using namespace lodestone;
using Clock = std::chrono::steady_clock;

namespace {

double Sec(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

struct Mat {
  uint32_t dim = 0;
  size_t n = 0;
  std::vector<float> f;
  const float* row(size_t i) const { return f.data() + i * dim; }
};

template <class T>
std::vector<T> ReadVecs(const std::string& path, uint32_t* dim, size_t* rows, size_t limit) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", path.c_str());
    std::exit(2);
  }
  std::vector<T> out;
  int32_t d = 0;
  size_t r = 0;
  while (r < limit && in.read(reinterpret_cast<char*>(&d), 4)) {
    if (r == 0) *dim = static_cast<uint32_t>(d);
    if (static_cast<uint32_t>(d) != *dim) {
      std::fprintf(stderr, "%s: row %zu has dim %d\n", path.c_str(), r, d);
      std::exit(2);
    }
    const size_t at = out.size();
    out.resize(at + static_cast<size_t>(d));
    in.read(reinterpret_cast<char*>(out.data() + at), static_cast<std::streamsize>(d * sizeof(T)));
    ++r;
  }
  *rows = r;
  return out;
}

Mat ReadF(const std::string& p, size_t limit) {
  Mat m;
  m.f = ReadVecs<float>(p, &m.dim, &m.n, limit);
  return m;
}

std::vector<uint32_t> List(const std::string& s) {
  std::vector<uint32_t> v;
  size_t i = 0;
  while (i < s.size()) {
    size_t j = s.find(',', i);
    if (j == std::string::npos) j = s.size();
    v.push_back(static_cast<uint32_t>(std::stoul(s.substr(i, j - i))));
    i = j + 1;
  }
  return v;
}

long StatusKb(const char* key) {
  std::ifstream s("/proc/self/status");
  std::string line;
  const size_t n = std::strlen(key);
  while (std::getline(s, line))
    if (line.compare(0, n, key) == 0) return std::stol(line.substr(n));
  return -1;
}

uint64_t DirBytes(const fs::path& p) {
  uint64_t b = 0;
  if (fs::is_regular_file(p)) return fs::file_size(p);
  if (!fs::exists(p)) return 0;
  for (const auto& e : fs::recursive_directory_iterator(p))
    if (e.is_regular_file()) b += e.file_size();
  return b;
}

struct Args {
  std::string system, dir, work = "/tmp/ann_bench", out, run = "1", reuse;
  size_t n = SIZE_MAX, queries = 10000;
  uint32_t m = 16, efc = 200;
  std::vector<uint32_t> ef{10, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512};
};

Args Parse(int argc, char** argv) {
  Args a;
  if (argc < 3 || argc % 2 == 0) {
    std::fprintf(stderr, "usage: %s lodestone|lodestone-store|hnswlib|faiss-hnsw|faiss-flat <sift_dir> [flags]\n",
                 argv[0]);
    std::exit(2);
  }
  a.system = argv[1];
  a.dir = argv[2];
  for (int i = 3; i + 1 < argc; i += 2) {
    const std::string k = argv[i], v = argv[i + 1];
    if (k == "--n") a.n = std::stoull(v);
    else if (k == "--queries") a.queries = std::stoull(v);
    else if (k == "--m") a.m = static_cast<uint32_t>(std::stoul(v));
    else if (k == "--efc") a.efc = static_cast<uint32_t>(std::stoul(v));
    else if (k == "--ef") a.ef = List(v);
    else if (k == "--work") a.work = v;
    else if (k == "--out") a.out = v;
    else if (k == "--run") a.run = v;
    else if (k == "--reuse") a.reuse = v;
    else {
      std::fprintf(stderr, "unknown flag %s\n", k.c_str());
      std::exit(2);
    }
  }
  return a;
}

using Ids = std::vector<uint64_t>;  // one query's top-10, nearest first

double Recall10(const Ids& got, const Ids& want) {
  std::set<uint64_t> w(want.begin(), want.begin() + static_cast<long>(std::min<size_t>(10, want.size())));
  size_t hit = 0;
  for (size_t i = 0; i < std::min<size_t>(10, got.size()); ++i) hit += w.count(got[i]);
  return w.empty() ? 1.0 : double(hit) / double(w.size());
}

std::vector<Ids> GroundTruth(const Args& a, const Mat& base, const Mat& q) {
  std::vector<Ids> gt(q.n);
  if (base.n == 1000000) {
    uint32_t d = 0;
    size_t rows;
    auto g = ReadVecs<int32_t>(a.dir + "/sift_groundtruth.ivecs", &d, &rows, q.n);
    for (size_t i = 0; i < q.n; ++i)
      for (uint32_t j = 0; j < 10; ++j) gt[i].push_back(static_cast<uint64_t>(g[i * d + j]));
    return gt;
  }
  VectorTable t(base.dim);  // no graph: exact scan
  for (size_t i = 0; i < base.n; ++i) t.Upsert(i + 1, i, {base.row(i), base.dim}, {});
  const Snapshot snap = t.Read();
  std::atomic<size_t> next{0};
  std::vector<std::thread> ts;
  for (unsigned th = 0; th < std::max(1u, std::thread::hardware_concurrency()); ++th)
    ts.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < q.n;)
        for (const Hit& h : ExactTopK(snap, {q.row(i), q.dim}, 10, Metric::kL2)) gt[i].push_back(h.id);
    });
  for (auto& t2 : ts) t2.join();
  return gt;
}

// One system under test.
struct System {
  virtual ~System() = default;
  virtual void Build(const Mat& base) = 0;
  virtual void SetEf(uint32_t ef) = 0;
  virtual Ids Search(const float* q) = 0;
  virtual uint64_t Save(const fs::path& dir) = 0;  // bytes on disk, 0 if none
  virtual bool has_ef() const { return true; }
  virtual std::string notes() const { return ""; }
  // Batched search, one call for all queries; empty = not supported.
  virtual std::vector<Ids> SearchBatch(const Mat&) { return {}; }
};

struct LodestoneIndexOnly : System {
  uint32_t m, efc, ef = 64;
  std::unique_ptr<VectorTable> t;
  LodestoneIndexOnly(uint32_t m_, uint32_t efc_) : m(m_), efc(efc_) {}
  void Build(const Mat& base) override {
    t = std::make_unique<VectorTable>(base.dim, Metric::kL2, HnswParams{m, efc, 0x4c6f6465, true});
    for (size_t i = 0; i < base.n; ++i) t->Upsert(i + 1, i, {base.row(i), base.dim}, {});
  }
  void SetEf(uint32_t e) override { ef = e; }
  Ids Search(const float* q) override {
    const Snapshot snap = t->Read();
    Ids out;
    for (const Hit& h : HnswTopK(snap, {q, t->dim()}, 10, ef)) out.push_back(h.id);
    return out;
  }
  uint64_t Save(const fs::path&) override { return 0; }
  std::string notes() const override {
    return std::string("kernel ") + DistanceKernelName(ActiveDistanceKernel()) + ", no WAL";
  }
};

struct LodestoneStore : System {
  Options opts;
  fs::path dir;
  std::unique_ptr<Store> st;
  SearchParams sp;
  double reopen_s = 0;
  bool loaded = false;
  bool reuse = false;
  LodestoneStore(uint32_t m, uint32_t efc, fs::path d, bool r) : dir(std::move(d)), reuse(r) {
    opts.hnsw_m = m;
    opts.hnsw_ef_construction = efc;
  }
  void Build(const Mat& base) override {
    opts.dim = base.dim;
    if (reuse && fs::exists(dir / "MANIFEST")) {
      Check(Store::Open(dir.string(), opts, &st));
      if (st->Size() != base.n) {
        std::fprintf(stderr, "--reuse %s holds %llu vectors, want %zu\n", dir.c_str(),
                     static_cast<unsigned long long>(st->Size()), base.n);
        std::exit(2);
      }
      std::fprintf(stderr, "  reusing %s (build time below is the open, not a build)\n", dir.c_str());
      return;
    }
    fs::remove_all(dir);
    Check(Store::Open(dir.string(), opts, &st));
    for (size_t i = 0; i < base.n; ++i) {
      Check(st->Insert(i, {base.row(i), base.dim}, {}));
      if ((i + 1) % 100000 == 0) std::fprintf(stderr, "  inserted %zu\n", i + 1);
    }
  }
  void SetEf(uint32_t e) override { sp.ef = e; }
  Ids Search(const float* q) override {
    std::vector<Hit> hits;
    Check(st->Search({q, opts.dim}, 10, sp, &hits));
    Ids out;
    for (const Hit& h : hits) out.push_back(h.id);
    return out;
  }
  // Checkpoint (writes snapshot + index file), close, reopen: the reopened
  // store is the one searched, as a restarted server would be.
  uint64_t Save(const fs::path&) override {
    Check(st->Checkpoint());
    Check(st->Close());
    st.reset();
    const uint64_t bytes = DirBytes(dir);
    const auto t0 = Clock::now();
    Check(Store::Open(dir.string(), opts, &st));
    reopen_s = Sec(t0, Clock::now());
    loaded = st->OpenIndexStats().loaded_from_file;
    return bytes;
  }
  std::string notes() const override {
    char b[160];
    std::snprintf(b, sizeof b, "kernel %s, durable inserts, reopen %.2f s, index %s",
                  DistanceKernelName(ActiveDistanceKernel()), reopen_s, loaded ? "loaded from file" : "REBUILT");
    return b;
  }
  static void Check(const Status& s) {
    if (!s.ok()) {
      std::fprintf(stderr, "store: %s\n", s.ToString().c_str());
      std::exit(1);
    }
  }
};

struct Hnswlib : System {
  uint32_t m, efc;
  std::unique_ptr<hnswlib::L2Space> space;
  std::unique_ptr<hnswlib::HierarchicalNSW<float>> idx;
  fs::path reuse;  // a directory that holds (or will hold) hnswlib.bin
  Hnswlib(uint32_t m_, uint32_t efc_, fs::path r) : m(m_), efc(efc_), reuse(std::move(r)) {}
  void Build(const Mat& base) override {
    space = std::make_unique<hnswlib::L2Space>(base.dim);
    if (!reuse.empty() && fs::exists(reuse / "hnswlib.bin")) {
      idx = std::make_unique<hnswlib::HierarchicalNSW<float>>(space.get(), (reuse / "hnswlib.bin").string());
      return;
    }
    idx = std::make_unique<hnswlib::HierarchicalNSW<float>>(space.get(), base.n, m, efc);
    for (size_t i = 0; i < base.n; ++i) idx->addPoint(base.row(i), i);
    if (!reuse.empty()) {
      fs::create_directories(reuse);
      idx->saveIndex((reuse / "hnswlib.bin").string());
    }
  }
  void SetEf(uint32_t e) override { idx->setEf(e); }
  Ids Search(const float* q) override {
    auto pq = idx->searchKnn(q, 10);
    Ids out(pq.size());
    for (size_t i = pq.size(); i-- > 0; pq.pop()) out[i] = pq.top().second;
    return out;
  }
  uint64_t Save(const fs::path& d) override {
    const fs::path p = d / "hnswlib.bin";
    idx->saveIndex(p.string());
    return fs::file_size(p);
  }
  std::string notes() const override {
#if defined(USE_AVX512)
    return "SIMD AVX512 (compile-time)";
#elif defined(USE_AVX)
    return "SIMD AVX (compile-time)";
#else
    return "SIMD SSE or none";
#endif
  }
};

#ifdef LODESTONE_HAVE_FAISS
struct FaissBase : System {
  std::unique_ptr<faiss::Index> idx;
  uint32_t dim = 0;
  Ids Search(const float* q) override {
    faiss::idx_t I[10];
    float D[10];
    idx->search(1, q, 10, D, I, params());
    Ids out;
    for (int i = 0; i < 10; ++i)
      if (I[i] >= 0) out.push_back(static_cast<uint64_t>(I[i]));
    return out;
  }
  std::vector<Ids> SearchBatch(const Mat& q) override {
    std::vector<faiss::idx_t> I(q.n * 10);
    std::vector<float> D(q.n * 10);
    idx->search(static_cast<faiss::idx_t>(q.n), q.f.data(), 10, D.data(), I.data(), params());
    std::vector<Ids> out(q.n);
    for (size_t r = 0; r < q.n; ++r)
      for (int i = 0; i < 10; ++i)
        if (I[r * 10 + i] >= 0) out[r].push_back(static_cast<uint64_t>(I[r * 10 + i]));
    return out;
  }
  uint64_t Save(const fs::path& d) override {
    const fs::path p = d / "faiss.index";
    faiss::write_index(idx.get(), p.string().c_str());
    return fs::file_size(p);
  }
  virtual const faiss::SearchParameters* params() { return nullptr; }
  std::string notes() const override { return "libfaiss_avx2, OpenBLAS, omp threads 1"; }
};

struct FaissHnsw : FaissBase {
  uint32_t m, efc;
  faiss::SearchParametersHNSW sp;
  FaissHnsw(uint32_t m_, uint32_t efc_) : m(m_), efc(efc_) {}
  void Build(const Mat& base) override {
    auto h = std::make_unique<faiss::IndexHNSWFlat>(static_cast<int>(base.dim), static_cast<int>(m));
    h->hnsw.efConstruction = static_cast<int>(efc);
    h->add(static_cast<faiss::idx_t>(base.n), base.f.data());
    idx = std::move(h);
  }
  void SetEf(uint32_t e) override { sp.efSearch = static_cast<int>(e); }
  const faiss::SearchParameters* params() override { return &sp; }
};

struct FaissFlat : FaissBase {
  void Build(const Mat& base) override {
    auto f = std::make_unique<faiss::IndexFlatL2>(static_cast<int>(base.dim));
    f->add(static_cast<faiss::idx_t>(base.n), base.f.data());
    idx = std::move(f);
  }
  void SetEf(uint32_t) override {}
  bool has_ef() const override { return false; }
};
#endif  // LODESTONE_HAVE_FAISS

struct Row {
  double recall, mean, p50, p95, p99, qps;
};

Row Measure(System& s, const Mat& q, const std::vector<Ids>& gt) {
  for (size_t i = 0; i < std::min<size_t>(200, q.n); ++i) (void)s.Search(q.row(i));  // warm-up, untimed
  std::vector<double> lat(q.n);
  double rsum = 0, tot = 0;
  for (size_t i = 0; i < q.n; ++i) {
    const auto a = Clock::now();
    Ids r = s.Search(q.row(i));
    lat[i] = std::chrono::duration<double, std::micro>(Clock::now() - a).count();
    tot += lat[i];
    rsum += Recall10(r, gt[i]);
  }
  std::sort(lat.begin(), lat.end());
  const size_t n = q.n;
  return {rsum / double(n), tot / double(n), lat[n / 2], lat[n * 95 / 100], lat[n * 99 / 100],
          double(n) / (tot / 1e6)};
}

void Platform(const Args& a) {
  std::printf("system: %s | run %s | threads 1\n", a.system.c_str(), a.run.c_str());
#if defined(__clang__)
  std::printf("compiler: clang %s", __clang_version__);
#elif defined(__GNUC__)
  std::printf("compiler: g++ %s", __VERSION__);
#endif
#ifdef __OPTIMIZE__
  std::printf(" | optimized");
#endif
#ifdef NDEBUG
  std::printf(" | NDEBUG");
#endif
#ifdef __AVX2__
  std::printf(" | bench TU -mavx2");
#endif
#ifdef __AVX512F__
  std::printf(" | bench TU AVX512");
#endif
  std::printf("\nhnswlib (header, see build/baselines/VERSIONS)");
#ifdef LODESTONE_HAVE_FAISS
  std::printf(" | faiss %d.%d.%d | omp threads %d\n", FAISS_VERSION_MAJOR, FAISS_VERSION_MINOR, FAISS_VERSION_PATCH,
              omp_get_max_threads());
#else
  std::printf(" | built without faiss\n");
#endif
}

}  // namespace

int main(int argc, char** argv) {
  const Args a = Parse(argc, argv);
#ifdef LODESTONE_HAVE_FAISS
  omp_set_num_threads(1);
#endif
  Platform(a);

  const Mat base = ReadF(a.dir + "/sift_base.fvecs", a.n), q = ReadF(a.dir + "/sift_query.fvecs", a.queries);
  std::printf("SIFT: %zu base x %u, %zu queries, M %u, efc %u\n", base.n, base.dim, q.n, a.m, a.efc);
  const std::vector<Ids> gt = GroundTruth(a, base, q);
  std::printf("ground truth: %s\n", base.n == 1000000 ? "published sift_groundtruth.ivecs" : "exact scan");

  const fs::path work = fs::path(a.work) / (a.system + "-" + a.run);
  fs::remove_all(work);
  fs::create_directories(work);

  std::unique_ptr<System> sys;
  if (a.system == "lodestone") sys = std::make_unique<LodestoneIndexOnly>(a.m, a.efc);
  else if (a.system == "lodestone-store")
    sys = std::make_unique<LodestoneStore>(a.m, a.efc, a.reuse.empty() ? work / "store" : fs::path(a.reuse),
                                           !a.reuse.empty());
  else if (a.system == "hnswlib") sys = std::make_unique<Hnswlib>(a.m, a.efc, a.reuse);
#ifdef LODESTONE_HAVE_FAISS
  else if (a.system == "faiss-hnsw") sys = std::make_unique<FaissHnsw>(a.m, a.efc);
  else if (a.system == "faiss-flat") sys = std::make_unique<FaissFlat>();
#endif
  else {
    std::fprintf(stderr, "unknown system %s\n", a.system.c_str());
    return 2;
  }

  const long rss_before = StatusKb("VmRSS:");
  std::fflush(stdout);
  const auto t0 = Clock::now();
  sys->Build(base);
  const double build_s = Sec(t0, Clock::now());
  const long hwm_after_build = StatusKb("VmHWM:");
  const uint64_t disk = sys->Save(work);
  std::printf("build %.1f s | RSS before build %ld MiB | peak RSS after build %ld MiB (+%ld) | on disk %.1f MiB\n",
              build_s, rss_before / 1024, hwm_after_build / 1024, (hwm_after_build - rss_before) / 1024,
              double(disk) / (1 << 20));
  std::printf("notes: %s\n", sys->notes().c_str());

  FILE* csv = a.out.empty() ? nullptr : std::fopen(a.out.c_str(), "a");
  if (csv && std::ftell(csv) == 0)
    std::fprintf(csv, "system,run,n,m,efc,mode,ef,recall10,mean_us,p50_us,p95_us,p99_us,qps,build_s,rss_delta_mib,disk_mib\n");
  auto emit = [&](const char* mode, uint32_t ef, const Row& r) {
    std::printf("| %s | %s | %u | %.4f | %.1f | %.1f | %.1f | %.1f | %.0f |\n", a.system.c_str(), mode, ef, r.recall,
                r.mean, r.p50, r.p95, r.p99, r.qps);
    std::fflush(stdout);
    if (csv) {
      std::fprintf(csv, "%s,%s,%zu,%u,%u,%s,%u,%.5f,%.2f,%.2f,%.2f,%.2f,%.1f,%.2f,%ld,%.2f\n", a.system.c_str(),
                   a.run.c_str(), base.n, a.m, a.efc, mode, ef, r.recall, r.mean, r.p50, r.p95, r.p99, r.qps, build_s,
                   (hwm_after_build - rss_before) / 1024, double(disk) / (1 << 20));
      std::fflush(csv);
    }
  };

  std::printf("| system | mode | ef | recall@10 | mean µs | p50 µs | p95 µs | p99 µs | QPS |\n|---|---|---|---|---|---|---|---|---|\n");
  const std::vector<uint32_t> efs = sys->has_ef() ? a.ef : std::vector<uint32_t>{0};
  for (uint32_t ef : efs) {
    sys->SetEf(ef);
    emit("batch1", ef, Measure(*sys, q, gt));
    sys->SetEf(ef);
    const auto b0 = Clock::now();
    std::vector<Ids> res = sys->SearchBatch(q);
    const double bs = Sec(b0, Clock::now());
    if (!res.empty()) {
      double rsum = 0;
      for (size_t i = 0; i < q.n; ++i) rsum += Recall10(res[i], gt[i]);
      const double per = bs * 1e6 / double(q.n);
      emit("batched", ef, Row{rsum / double(q.n), per, 0, 0, 0, double(q.n) / bs});
    }
  }
  if (csv) std::fclose(csv);
  fs::remove_all(work);
  return 0;
}
