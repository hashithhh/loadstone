// Measures what the flush policy costs on this machine, to close OD-1 with a
// number instead of a guess. Prints one row per mode:
//
//   none          write() only                       (no durability, the floor)
//   fsync         write + fsync per record
//   fdatasync     write + fdatasync per record        (file grows: size must be synced)
//   fallocate     fallocate'd file, fdatasync         (ext4: unwritten extents still need a journal commit)
//   prezeroed     file pre-written with zeros + fsync, then overwrite + fdatasync
//   group-B       prezeroed, one fdatasync per B records (what group commit buys at queue depth B)
//
// usage: lodestone_bench_fsync [dir=.] [records=2000] [record_bytes=600]
// Run it on the filesystem the store will use, and record kernel, fs and
// mount options with the result (OD-8).
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

enum class Sync { kNone, kFsync, kFdatasync };

struct Mode {
  std::string name;
  Sync sync;
  bool fallocate = false;
  bool prezero = false;
  int group = 1;
};

void Check(bool ok, const char* what) {
  if (!ok) {
    std::perror(what);
    std::exit(1);
  }
}

void Run(const std::string& dir, const Mode& m, int records, size_t rec_bytes) {
  std::string path = dir + "/lodestone-bench-fsync.tmp";
  ::unlink(path.c_str());
  int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0644);
  Check(fd >= 0, "open");
  const off_t total = static_cast<off_t>(records) * static_cast<off_t>(rec_bytes);
  if (m.fallocate) Check(::fallocate(fd, 0, 0, total) == 0, "fallocate");
  if (m.prezero) {
    std::vector<char> z(1 << 20, 0);
    for (off_t off = 0; off < total; off += static_cast<off_t>(z.size()))
      Check(::pwrite(fd, z.data(), z.size(), off) >= 0, "pwrite zeros");
    Check(::fsync(fd) == 0, "fsync prezero");
  }
  {  // directory entry durable too, as the WAL does when it creates a segment
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    Check(dfd >= 0 && ::fsync(dfd) == 0, "fsync dir");
    ::close(dfd);
  }

  std::vector<char> rec(rec_bytes, 'x');
  std::vector<double> lat_us;  // latency to "ack" of each record
  lat_us.reserve(static_cast<size_t>(records));
  std::vector<Clock::time_point> pending;
  auto start = Clock::now();
  for (int i = 0; i < records; ++i) {
    auto t0 = Clock::now();
    Check(::pwrite(fd, rec.data(), rec.size(), static_cast<off_t>(i) * static_cast<off_t>(rec_bytes)) ==
              static_cast<ssize_t>(rec.size()),
          "pwrite");
    pending.push_back(t0);
    if (static_cast<int>(pending.size()) == m.group || i == records - 1) {
      if (m.sync == Sync::kFsync) Check(::fsync(fd) == 0, "fsync");
      if (m.sync == Sync::kFdatasync) Check(::fdatasync(fd) == 0, "fdatasync");
      auto t1 = Clock::now();
      for (auto tp : pending) lat_us.push_back(std::chrono::duration<double, std::micro>(t1 - tp).count());
      pending.clear();
    }
  }
  double secs = std::chrono::duration<double>(Clock::now() - start).count();
  ::close(fd);
  ::unlink(path.c_str());

  std::sort(lat_us.begin(), lat_us.end());
  auto pct = [&](double p) { return lat_us[std::min(lat_us.size() - 1, static_cast<size_t>(p * static_cast<double>(lat_us.size())))]; };
  std::printf("%-12s %10.0f %10.1f %10.1f %10.1f\n", m.name.c_str(), records / secs, pct(0.50), pct(0.99),
              lat_us.back());
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : ".";
  int records = argc > 2 ? std::atoi(argv[2]) : 2000;
  size_t rec_bytes = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 600;

  std::vector<Mode> modes = {
      {"none", Sync::kNone},
      {"fsync", Sync::kFsync},
      {"fdatasync", Sync::kFdatasync},
      {"fallocate", Sync::kFdatasync, true},
      {"prezeroed", Sync::kFdatasync, false, true},
  };
  for (int g : {8, 64}) modes.push_back({"group-" + std::to_string(g), Sync::kFdatasync, false, true, g});

  std::printf("dir=%s records=%d record_bytes=%zu\n", dir.c_str(), records, rec_bytes);
  std::printf("%-12s %10s %10s %10s %10s\n", "mode", "rec/s", "p50_us", "p99_us", "max_us");
  for (const auto& m : modes) Run(dir, m, records, rec_bytes);
  std::printf("\ngroup-B latency is per record from its write to the shared flush; it assumes B writers "
              "are queued, which a single-threaded caller never has.\n");
  return 0;
}
