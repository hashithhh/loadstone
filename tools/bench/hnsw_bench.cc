// HNSW benchmark on SIFT1M (phase 3.4, D4; OD-2 sweep; 3.4a; ADR-015).
//
// In-process, through the same VectorTable + HnswGraph the Store uses, without
// the WAL (a durable insert costs ~1 ms of fdatasync, which would measure the
// disk, not the index). Searches are single-threaded unless stated.
//
//   hnsw_bench gt         <sift_dir>                  exact index vs published ground truth
//   hnsw_bench sweep      <sift_dir> [flags]          build + recall/latency per (M, efc, ef)
//   hnsw_bench deleted    <sift_dir> [flags]          recall at deleted fractions, before/after compaction
//   hnsw_bench concurrent <sift_dir> [flags]          ADR-015: recall/latency with a concurrent writer
//
// Flags: --n N (base vectors, default all)  --queries Q (default all 10k)
//        --m 8,16  --efc 100,200  --ef 10,20,...  --frac 0.1,0.3,0.5
//        --kernel scalar|avx2  --threads T (ground truth only)  --seed S  --reps R
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "lodestone/distance.h"
#include "lodestone/exact_index.h"
#include "vector_table.h"

using namespace lodestone;
using Clock = std::chrono::steady_clock;

namespace {

double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

struct Mat {
  uint32_t dim = 0;
  size_t n = 0;
  std::vector<float> f;
  const float* row(size_t i) const { return f.data() + i * dim; }
};

// .fvecs / .ivecs: per row, int32 dim then dim values.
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

std::vector<double> List(const std::string& s) {
  std::vector<double> v;
  size_t i = 0;
  while (i < s.size()) {
    size_t j = s.find(',', i);
    if (j == std::string::npos) j = s.size();
    v.push_back(std::stod(s.substr(i, j - i)));
    i = j + 1;
  }
  return v;
}

struct Args {
  std::string cmd, dir;
  size_t n = SIZE_MAX, queries = 10000;
  std::vector<double> m{16}, efc{200}, ef{10, 16, 32, 64, 128, 256}, frac{0.1, 0.3, 0.5};
  std::string kernel = "avx2";
  unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  uint64_t seed = 0x4c6f6465;
  int reps = 3;
};

Args Parse(int argc, char** argv) {
  Args a;
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s gt|sweep|deleted|concurrent <sift_dir> [flags]\n", argv[0]);
    std::exit(2);
  }
  a.cmd = argv[1];
  a.dir = argv[2];
  for (int i = 3; i + 1 < argc; i += 2) {
    std::string k = argv[i], v = argv[i + 1];
    if (k == "--n") a.n = std::stoull(v);
    else if (k == "--queries") a.queries = std::stoull(v);
    else if (k == "--m") a.m = List(v);
    else if (k == "--efc") a.efc = List(v);
    else if (k == "--ef") a.ef = List(v);
    else if (k == "--frac") a.frac = List(v);
    else if (k == "--kernel") a.kernel = v;
    else if (k == "--threads") a.threads = static_cast<unsigned>(std::stoul(v));
    else if (k == "--seed") a.seed = std::stoull(v);
    else if (k == "--reps") a.reps = std::stoi(v);
    else {
      std::fprintf(stderr, "unknown flag %s\n", k.c_str());
      std::exit(2);
    }
  }
  return a;
}

long PeakRssKb() {
  std::ifstream s("/proc/self/status");
  std::string line;
  while (std::getline(s, line))
    if (line.rfind("VmHWM:", 0) == 0) return std::stol(line.substr(6));
  return -1;
}

void Platform(const Args& a) {
  std::printf("kernel: %s | threads(gt): %u | ", DistanceKernelName(ActiveDistanceKernel()), a.threads);
#if defined(__clang__)
  std::printf("compiler: clang %s", __clang_version__);
#elif defined(__GNUC__)
  std::printf("compiler: g++ %s", __VERSION__);
#endif
#ifdef NDEBUG
  std::printf(" | NDEBUG");
#endif
  std::printf("\n");
  std::fflush(stdout);
}

// Exact top-k for every query over `snap`, split across threads.
std::vector<std::vector<Hit>> ExactAll(const Snapshot& snap, const Mat& q, size_t nq, uint32_t k, unsigned threads) {
  std::vector<std::vector<Hit>> gt(nq);
  std::atomic<size_t> next{0};
  std::vector<std::thread> ts;
  for (unsigned t = 0; t < threads; ++t)
    ts.emplace_back([&] {
      for (size_t i; (i = next.fetch_add(1)) < nq;)
        gt[i] = ExactTopK(snap, {q.row(i), q.dim}, k, Metric::kL2);
    });
  for (auto& t : ts) t.join();
  return gt;
}

double Recall10(const std::vector<Hit>& got, const std::vector<Hit>& want) {
  std::set<uint64_t> w;
  for (size_t i = 0; i < std::min<size_t>(10, want.size()); ++i) w.insert(want[i].id);
  size_t hit = 0;
  for (size_t i = 0; i < std::min<size_t>(10, got.size()); ++i) hit += w.count(got[i].id);
  return w.empty() ? 1.0 : double(hit) / double(w.size());
}

struct Row {
  double recall, p50, p95, qps;
};
Row Measure(const Snapshot& snap, const Mat& q, size_t nq, uint32_t ef, const std::vector<std::vector<Hit>>& gt) {
  std::vector<double> lat(nq);
  double rsum = 0;
  // warm-up pass over 200 queries, not timed
  for (size_t i = 0; i < std::min<size_t>(200, nq); ++i) (void)HnswTopK(snap, {q.row(i), q.dim}, 10, ef);
  const auto t0 = Clock::now();
  for (size_t i = 0; i < nq; ++i) {
    const auto a = Clock::now();
    auto r = HnswTopK(snap, {q.row(i), q.dim}, 10, ef);
    lat[i] = std::chrono::duration<double, std::micro>(Clock::now() - a).count();
    rsum += Recall10(r, gt[i]);
  }
  const double total = Ms(t0, Clock::now());
  std::sort(lat.begin(), lat.end());
  return {rsum / double(nq), lat[nq / 2], lat[nq * 95 / 100], double(nq) / (total / 1000.0)};
}

std::unique_ptr<VectorTable> Build(const Mat& base, size_t n, uint32_t m, uint32_t efc, uint64_t seed, double* ms) {
  auto t = std::make_unique<VectorTable>(base.dim, Metric::kL2, HnswParams{m, efc, seed, true});
  const auto t0 = Clock::now();
  for (size_t i = 0; i < n; ++i) {
    t->Upsert(i + 1, i, {base.row(i), base.dim}, {});
    if ((i + 1) % 100000 == 0) {
      std::fprintf(stderr, "  built %zu (%.0f s)\n", i + 1, Ms(t0, Clock::now()) / 1000);
    }
  }
  *ms = Ms(t0, Clock::now());
  return t;
}

// Published ground truth for the full base set; exact computation otherwise.
std::vector<std::vector<Hit>> GroundTruth(const Args& a, const Snapshot& snap, const Mat& q, size_t nq, size_t n) {
  if (n == 1000000) {
    uint32_t d;
    size_t rows;
    auto g = ReadVecs<int32_t>(a.dir + "/sift_groundtruth.ivecs", &d, &rows, nq);
    std::vector<std::vector<Hit>> gt(nq);
    for (size_t i = 0; i < nq; ++i)
      for (uint32_t j = 0; j < 10; ++j) gt[i].push_back({static_cast<uint64_t>(g[i * d + j]), 0.f});
    std::printf("ground truth: published sift_groundtruth.ivecs (checked against the exact index by `gt`)\n");
    return gt;
  }
  const auto t0 = Clock::now();
  auto gt = ExactAll(snap, q, nq, 10, a.threads);
  std::printf("ground truth: exact index over the first %zu base vectors (%.1f s, %u threads)\n", n,
              Ms(t0, Clock::now()) / 1000, a.threads);
  return gt;
}

int CmdGt(const Args& a) {
  const Mat base = ReadF(a.dir + "/sift_base.fvecs", SIZE_MAX), q = ReadF(a.dir + "/sift_query.fvecs", a.queries);
  uint32_t d;
  size_t rows;
  auto g = ReadVecs<int32_t>(a.dir + "/sift_groundtruth.ivecs", &d, &rows, a.queries);
  std::printf("base %zu x %u, queries %zu, ground truth %zu x %u\n", base.n, base.dim, q.n, rows, d);
  VectorTable t(base.dim);  // no graph
  for (size_t i = 0; i < base.n; ++i) t.Upsert(i + 1, i, {base.row(i), base.dim}, {});
  const auto t0 = Clock::now();
  auto ex = ExactAll(t.Read(), q, q.n, 100, a.threads);
  std::printf("exact top-100 for %zu queries: %.1f s on %u threads\n", q.n, Ms(t0, Clock::now()) / 1000, a.threads);
  size_t exact10 = 0, exact100 = 0, set10 = 0, tie_only = 0, worse = 0;
  for (size_t i = 0; i < q.n; ++i) {
    bool same10 = true, same100 = true;
    for (uint32_t j = 0; j < 100; ++j) {
      const bool eq = ex[i][j].id == static_cast<uint64_t>(g[i * d + j]);
      same100 &= eq;
      if (j < 10) same10 &= eq;
    }
    exact10 += same10;
    exact100 += same100;
    std::set<uint64_t> a10, b10;
    for (uint32_t j = 0; j < 10; ++j) {
      a10.insert(ex[i][j].id);
      b10.insert(static_cast<uint64_t>(g[i * d + j]));
    }
    if (a10 == b10) {
      ++set10;
      continue;
    }
    // Differences must be ties: the published id's distance equals ours at that rank.
    bool ties = true;
    for (uint32_t j = 0; j < 10; ++j) {
      const float dg = Distance(Metric::kL2, q.row(i), base.row(static_cast<size_t>(g[i * d + j])), base.dim);
      if (dg != ex[i][j].distance) ties = false;
    }
    ties ? ++tie_only : ++worse;
  }
  std::printf("top-10 identical in order: %zu / %zu\n", exact10, q.n);
  std::printf("top-100 identical in order: %zu / %zu\n", exact100, q.n);
  std::printf("top-10 same set: %zu / %zu; differ only by ties: %zu; differ otherwise: %zu\n", set10, q.n, tie_only,
              worse);
  return worse == 0 ? 0 : 1;
}

int CmdSweep(const Args& a) {
  const Mat base = ReadF(a.dir + "/sift_base.fvecs", a.n), q = ReadF(a.dir + "/sift_query.fvecs", a.queries);
  const size_t n = base.n, nq = q.n;
  std::printf("SIFT: %zu base, %zu queries\n", n, nq);
  std::vector<std::vector<Hit>> gt;
  std::printf("| M | efc | build s | peak RSS MiB | ef | recall@10 | p50 µs | p95 µs | QPS |\n|---|---|---|---|---|---|---|---|---|\n");
  for (double m : a.m)
    for (double efc : a.efc) {
      double bms;
      auto t = Build(base, n, static_cast<uint32_t>(m), static_cast<uint32_t>(efc), a.seed, &bms);
      const Snapshot snap = t->Read();
      if (gt.empty()) {
        std::fflush(stdout);
        gt = GroundTruth(a, snap, q, nq, n);
      }
      for (double ef : a.ef) {
        Row best{0, 1e30, 1e30, 0};
        double rec = 0;
        for (int r = 0; r < a.reps; ++r) {  // recall is deterministic; latency takes the median run by p50
          Row x = Measure(snap, q, nq, static_cast<uint32_t>(ef), gt);
          rec = x.recall;
          if (x.p50 < best.p50) best = x;
        }
        std::printf("| %g | %g | %.1f | %ld | %g | %.4f | %.0f | %.0f | %.0f |\n", m, efc, bms / 1000,
                    PeakRssKb() / 1024, ef, rec, best.p50, best.p95, best.qps);
        std::fflush(stdout);
      }
    }
  return 0;
}

int CmdDeleted(const Args& a) {
  const Mat base = ReadF(a.dir + "/sift_base.fvecs", a.n), q = ReadF(a.dir + "/sift_query.fvecs", a.queries);
  const size_t n = base.n, nq = q.n;
  const auto m = static_cast<uint32_t>(a.m[0]), efc = static_cast<uint32_t>(a.efc[0]);
  std::printf("SIFT: %zu base, %zu queries, M %u, efc %u\n", n, nq, m, efc);
  std::printf("| deleted | state | ef | recall@10 | p50 µs | p95 µs | QPS |\n|---|---|---|---|---|---|---|\n");
  for (double f : a.frac) {
    double bms;
    auto t = Build(base, n, m, efc, a.seed, &bms);
    std::mt19937_64 rng(a.seed ^ 0xDE1);
    std::vector<uint64_t> ids(n);
    for (size_t i = 0; i < n; ++i) ids[i] = i;
    std::shuffle(ids.begin(), ids.end(), rng);
    const size_t kill = static_cast<size_t>(f * double(n));
    uint64_t lsn = n;
    for (size_t i = 0; i < kill; ++i) t->Remove(++lsn, ids[i]);
    auto run = [&](const char* state) {
      const Snapshot snap = t->Read();
      std::printf("| %.0f%% | %s: mean degree L0 %.2f, L1 %.2f | | | | | |\n", f * 100, state,
                  snap.graph()->MeanDegree(0), snap.graph()->MeanDegree(1));
      const auto t0 = Clock::now();
      auto gt = ExactAll(snap, q, nq, 10, a.threads);
      std::fprintf(stderr, "  gt %.1f s\n", Ms(t0, Clock::now()) / 1000);
      for (double ef : a.ef) {
        Row x = Measure(snap, q, nq, static_cast<uint32_t>(ef), gt);
        std::printf("| %.0f%% | %s | %g | %.4f | %.0f | %.0f | %.0f |\n", f * 100, state, ef, x.recall, x.p50, x.p95,
                    x.qps);
        std::fflush(stdout);
      }
    };
    run("tombstoned");
    const auto c0 = Clock::now();
    t->Compact();
    std::printf("| %.0f%% | compaction took %.1f s | | | | | |\n", f * 100, Ms(c0, Clock::now()) / 1000);
    run("compacted");
    // Control: a fresh build over the survivors, inserted in the order
    // compaction numbers them. What a perfect repair would match.
    {
      std::vector<bool> dead(n, false);
      for (size_t i = 0; i < kill; ++i) dead[ids[i]] = true;
      const auto r0 = Clock::now();
      t = std::make_unique<VectorTable>(base.dim, Metric::kL2, HnswParams{m, efc, a.seed, true});
      for (size_t i = 0; i < n; ++i)
        if (!dead[i]) t->Upsert(i + 1, i, {base.row(i), base.dim}, {});
      std::printf("| %.0f%% | rebuild took %.1f s | | | | | |\n", f * 100, Ms(r0, Clock::now()) / 1000);
      run("rebuilt");
    }
  }
  return 0;
}

// ADR-015: one writer inserts base[n0..n) while readers search with a filter
// that admits only nodes < n0. The answer set is then fixed (the first n0
// vectors), so recall during the writes and on the quiesced graph compare
// like for like. A neighbour list half-rewritten under a reader changes only
// the route.
int CmdConcurrent(const Args& a) {
  const Mat base = ReadF(a.dir + "/sift_base.fvecs", a.n), q = ReadF(a.dir + "/sift_query.fvecs", a.queries);
  const size_t n = base.n, n0 = n / 2, nq = q.n;
  const auto m = static_cast<uint32_t>(a.m[0]), efc = static_cast<uint32_t>(a.efc[0]);
  const auto ef = static_cast<uint32_t>(a.ef[0]);
  std::printf("SIFT: first %zu indexed, %zu inserted concurrently, %zu queries, M %u efc %u ef %u\n", n0, n - n0, nq,
              m, efc, ef);
  double bms;
  auto t = Build(base, n0, m, efc, a.seed, &bms);
  const auto gt = ExactAll(t->Read(), q, nq, 10, a.threads);
  auto pass = [&](const HnswGraph* g, std::vector<double>* lat) {
    double rsum = 0;
    std::vector<HnswGraph::Cand> out;
    for (size_t i = 0; i < nq; ++i) {
      const auto t0 = Clock::now();
      g->Search(q.row(i), 10, ef, [n0](uint32_t v) { return v < n0; }, &out);
      lat->push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
      std::vector<Hit> hits;
      for (auto& c : out) hits.push_back({c.second, c.first});
      rsum += Recall10(hits, gt[i]);
    }
    return rsum / double(nq);
  };
  auto p95 = [](std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() * 95 / 100];
  };
  auto p50 = [](std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
  };
  const HnswGraph* g = t->Read().graph();
  std::printf("| phase | passes | recall@10 (min..max) | p50 µs | p95 µs |\n|---|---|---|---|---|\n");
  {
    std::vector<double> lat, rec;
    for (int r = 0; r < a.reps; ++r) rec.push_back(pass(g, &lat));
    std::printf("| quiesced, %zu nodes | %d | %.4f..%.4f | %.0f | %.0f |\n", n0, a.reps,
                *std::min_element(rec.begin(), rec.end()), *std::max_element(rec.begin(), rec.end()), p50(lat), p95(lat));
  }
  std::atomic<bool> done{false};
  std::thread writer([&] {
    for (size_t i = n0; i < n; ++i) t->Upsert(i + 1, i, {base.row(i), base.dim}, {});
    done = true;
  });
  std::vector<double> lat, rec;
  int passes = 0;
  while (!done.load()) {
    const double r = pass(g, &lat);
    if (!done.load()) {  // count only passes that ran entirely under writes
      rec.push_back(r);
      ++passes;
    }
  }
  writer.join();
  if (!rec.empty())
    std::printf("| during %zu inserts | %d | %.4f..%.4f | %.0f | %.0f |\n", n - n0, passes,
                *std::min_element(rec.begin(), rec.end()), *std::max_element(rec.begin(), rec.end()), p50(lat), p95(lat));
  {
    std::vector<double> l2, r2;
    for (int r = 0; r < a.reps; ++r) r2.push_back(pass(g, &l2));
    std::printf("| after, %zu nodes (filter: first %zu) | %d | %.4f..%.4f | %.0f | %.0f |\n", n, n0, a.reps,
                *std::min_element(r2.begin(), r2.end()), *std::max_element(r2.begin(), r2.end()), p50(l2), p95(l2));
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Args a = Parse(argc, argv);
  if (!SetDistanceKernel(a.kernel == "scalar" ? DistanceKernel::kScalar : DistanceKernel::kAvx2)) {
    std::fprintf(stderr, "kernel %s not available\n", a.kernel.c_str());
    return 2;
  }
  Platform(a);
  if (a.cmd == "gt") return CmdGt(a);
  if (a.cmd == "sweep") return CmdSweep(a);
  if (a.cmd == "deleted") return CmdDeleted(a);
  if (a.cmd == "concurrent") return CmdConcurrent(a);
  std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
  return 2;
}
