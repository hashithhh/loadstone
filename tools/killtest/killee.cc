// The process the kill test kills. It wraps the author's Store and speaks a
// tiny line protocol on stdin/stdout, so the parent never links the store and
// survives every kill.
//
//   lodestone_killee serve  <dir> <dim> <seed>
//     stdin:  "I <id>"  insert MakePayload(seed, id)
//             "D <id>"  remove
//             "C"       checkpoint
//     stdout: "A" after the op returned OK (this is the ack the parent logs),
//             "E <status>" otherwise. Exits non-zero on IOError (fsync is fatal).
//
//     With LODESTONE_KILLEE_READERS=N (phase 2.3, D3), N reader threads search
//     and look up ids while the writes run, and re-check every vector they get
//     against MakePayload(seed, id). They report on the same stdout:
//       "R <reads>"  running total of checked reads (every 256 reads)
//       "X <what>"   a torn/partial/impossible read (the trial fails)
//
//   lodestone_killee verify <dir> <dim> <seed>
//     Opens (recovers) the store and prints:
//       "T <recovery_ns>"            time spent in Store::Open
//       "L <id> <1|0>"               each live id; 1 if vector+meta match the payload
//       "N <size>"                   Store::Size(), then exits 0
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "lodestone/exact_index.h"
#include "lodestone/store.h"
#include "payload.h"

using namespace lodestone;

namespace {

void Out(const std::string& s) {
  std::string line = s + "\n";
  const char* p = line.data();
  size_t n = line.size();
  while (n) {
    ssize_t w = ::write(STDOUT_FILENO, p, n);
    if (w < 0) std::_Exit(3);
    p += w;
    n -= static_cast<size_t>(w);
  }
}

[[noreturn]] void Die(const char* what, const Status& s) {
  std::fprintf(stderr, "killee: %s: %s\n", what, s.ToString().c_str());
  std::_Exit(2);
}

// D3 reader. Runs until the process is killed. Every result must be one the
// writer could have produced: right bytes for its id, right distance, sorted,
// no id twice.
void Reader(const Store* st, uint32_t dim, uint64_t seed, int t, const std::atomic<uint64_t>* max_id,
            std::atomic<uint64_t>* reads) {
  std::mt19937_64 rng(seed * 1000 + static_cast<uint64_t>(t));
  std::vector<Hit> hits;
  std::vector<float> v;
  std::vector<uint8_t> m;
  int reported = 0;
  auto violation = [&](const std::string& what) {
    if (reported++ < 3) Out("X " + what);
  };
  for (;;) {
    if (rng() % 2) {
      auto q = testing::MakePayload(seed ^ 0x5151, rng(), dim).vec;
      Status s = st->Search(q, 10, {}, &hits);
      if (!s.ok()) {
        violation("search: " + s.ToString());
        continue;
      }
      for (size_t i = 0; i < hits.size(); ++i) {
        auto p = testing::MakePayload(seed, hits[i].id, dim);
        if (hits[i].distance != Distance(Metric::kL2, q.data(), p.vec.data(), dim))
          violation("id " + std::to_string(hits[i].id) + " distance does not match its payload");
        if (i && detail::Better(hits[i], hits[i - 1])) violation("hits out of order");
        for (size_t j = 0; j < i; ++j)
          if (hits[j].id == hits[i].id) violation("id " + std::to_string(hits[i].id) + " twice in one result");
      }
    } else {
      const uint64_t hi = max_id->load(std::memory_order_relaxed);
      const uint64_t id = 1 + rng() % (hi + 1);
      Status s = st->Get(id, &v, &m);
      if (s.ok()) {
        auto p = testing::MakePayload(seed, id, dim);
        if (v != p.vec || m != p.meta) violation("Get(" + std::to_string(id) + ") bytes differ from payload");
      } else if (s.code() != Status::Code::kNotFound) {
        violation("get: " + s.ToString());
      }
    }
    const uint64_t n = reads->fetch_add(1, std::memory_order_relaxed) + 1;
    if (n % 256 == 0) Out("R " + std::to_string(n));
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::fprintf(stderr, "usage: %s serve|verify <dir> <dim> <seed>\n", argv[0]);
    return 64;
  }
  const std::string mode = argv[1];
  Options opts;
  opts.dim = static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10));
  // Small automatic-checkpoint threshold so kills also land inside the
  // checkpoints the store starts on its own, not only explicit "C" ops.
  if (const char* c = std::getenv("LODESTONE_KILLEE_CKPT_BYTES")) opts.checkpoint_wal_bytes = std::strtoull(c, nullptr, 10);
  const uint64_t seed = std::strtoull(argv[4], nullptr, 10);

  auto t0 = std::chrono::steady_clock::now();
  std::unique_ptr<Store> st;
  Status s = Store::Open(argv[2], opts, &st);
  auto t1 = std::chrono::steady_clock::now();
  if (!s.ok()) Die("open", s);

  if (mode == "verify") {
    Out("T " + std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    Status fe = st->ForEachId([&](uint64_t id) {
      std::vector<float> v;
      std::vector<uint8_t> m;
      Status g = st->Get(id, &v, &m);
      auto p = testing::MakePayload(seed, id, opts.dim);
      bool match = g.ok() && v == p.vec && m == p.meta;
      Out("L " + std::to_string(id) + (match ? " 1" : " 0"));
    });
    if (!fe.ok()) Die("for_each", fe);
    Out("N " + std::to_string(st->Size()));
    Status c = st->Close();
    if (!c.ok()) Die("close", c);
    return 0;
  }
  if (mode != "serve") return 64;

  std::atomic<uint64_t> max_id{0}, reads{0};
  int nreaders = 0;
  if (const char* r = std::getenv("LODESTONE_KILLEE_READERS")) nreaders = std::atoi(r);
  for (int t = 0; t < nreaders; ++t)
    std::thread(Reader, st.get(), opts.dim, seed, t, &max_id, &reads).detach();  // die with the process

  char buf[128];
  FILE* in = stdin;
  while (std::fgets(buf, sizeof buf, in)) {
    Status r;
    if (buf[0] == 'I') {
      uint64_t id = std::strtoull(buf + 2, nullptr, 10);
      if (id > max_id.load(std::memory_order_relaxed)) max_id.store(id, std::memory_order_relaxed);
      auto p = testing::MakePayload(seed, id, opts.dim);
      r = st->Insert(id, p.vec, p.meta);
    } else if (buf[0] == 'D') {
      r = st->Remove(std::strtoull(buf + 2, nullptr, 10));
    } else if (buf[0] == 'C') {
      r = st->Checkpoint();
    } else {
      continue;
    }
    if (r.ok()) {
      Out("A");
    } else {
      Out("E " + r.ToString());
      if (r.code() == Status::Code::kIOError) std::_Exit(5);
    }
  }
  // Readers are detached and still running: leave without destroying the store.
  if (nreaders) std::_Exit(st->Close().ok() ? 0 : 6);
  Status c = st->Close();
  return c.ok() ? 0 : 6;
}
