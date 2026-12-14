// Kill test runner (1.6, D1/D2). See "Kill test (D1, D2, D3)" in the design.
//
// One trial:
//   1. spawn `killee serve`, drive a seeded random workload one op at a time,
//      and record every ack in a ledger that lives here, outside the store;
//   2. kill the child: SIGKILL after a random delay, or let it kill itself at
//      a named test point (stratified, 1.6c);
//   3. in power-loss mode, tell LazyFS to drop every unsynced page (1.6a);
//   4. spawn `killee verify`, which recovers the store, and check:
//        - every acked insert is present and byte-identical
//        - every acked delete is absent
//        - every in-flight op ("maybe") is wholly applied or wholly absent
//        - nothing is present that was never attempted
//   5. the next trial continues on the same directory, so every trial is also
//      a "second kill after recovery".
//
// The checker's rules are the author's to defend; this file only automates them.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct Args {
  std::string killee, dir, out = "killtest.csv", points_file, lazyfs_fifo, lazyfs_done_fifo;
  int trials = 100;
  uint64_t seed = 1;
  uint32_t dim = 16;
  int max_ms = 400;
  double point_fraction = 0.3;
  double ack_kill_fraction = 0.3;
  double delete_p = 0.15, checkpoint_p = 0.02;
};

[[noreturn]] void Usage() {
  std::fprintf(stderr,
               "usage: lodestone_killtest --killee PATH --dir DIR [--trials N] [--seed S] [--dim D]\n"
               "         [--max-ms MS] [--points FILE] [--point-fraction F] [--ack-kill-fraction F] [--lazyfs-fifo PATH --lazyfs-done-fifo PATH]\n"
               "         [--delete-p P] [--checkpoint-p P] [--out results.csv]\n");
  std::exit(64);
}

Args Parse(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    if (i + 1 >= argc) Usage();
    std::string v = argv[++i];
    if (k == "--killee") a.killee = v;
    else if (k == "--dir") a.dir = v;
    else if (k == "--out") a.out = v;
    else if (k == "--points") a.points_file = v;
    else if (k == "--lazyfs-fifo") a.lazyfs_fifo = v;
    else if (k == "--lazyfs-done-fifo") a.lazyfs_done_fifo = v;
    else if (k == "--trials") a.trials = std::stoi(v);
    else if (k == "--seed") a.seed = std::stoull(v);
    else if (k == "--dim") a.dim = static_cast<uint32_t>(std::stoul(v));
    else if (k == "--max-ms") a.max_ms = std::stoi(v);
    else if (k == "--point-fraction") a.point_fraction = std::stod(v);
    else if (k == "--ack-kill-fraction") a.ack_kill_fraction = std::stod(v);
    else if (k == "--delete-p") a.delete_p = std::stod(v);
    else if (k == "--checkpoint-p") a.checkpoint_p = std::stod(v);
    else Usage();
  }
  if (a.killee.empty() || a.dir.empty()) Usage();
  return a;
}

struct Child {
  pid_t pid = -1;
  int to = -1;    // child's stdin
  int from = -1;  // child's stdout
};

Child Spawn(const Args& a, const char* mode, const std::string& kill_at) {
  int in[2], out[2];
  if (::pipe2(in, O_CLOEXEC) || ::pipe2(out, O_CLOEXEC)) std::perror("pipe"), std::exit(1);
  pid_t pid = ::fork();
  if (pid < 0) std::perror("fork"), std::exit(1);
  if (pid == 0) {
    ::dup2(in[0], STDIN_FILENO);
    ::dup2(out[1], STDOUT_FILENO);
    if (kill_at.empty()) ::unsetenv("LODESTONE_KILL_AT");
    else ::setenv("LODESTONE_KILL_AT", kill_at.c_str(), 1);
    std::string dim = std::to_string(a.dim), seed = std::to_string(a.seed);
    ::execl(a.killee.c_str(), a.killee.c_str(), mode, a.dir.c_str(), dim.c_str(), seed.c_str(), nullptr);
    std::perror("exec killee");
    std::_Exit(127);
  }
  ::close(in[0]);
  ::close(out[1]);
  return {pid, in[1], out[0]};
}

// Reads one line; returns false on EOF (child died) or when the deadline passes.
bool ReadLine(int fd, std::string& buf, std::string& line, std::chrono::steady_clock::time_point deadline,
              bool* timed_out) {
  *timed_out = false;
  for (;;) {
    if (auto nl = buf.find('\n'); nl != std::string::npos) {
      line = buf.substr(0, nl);
      buf.erase(0, nl + 1);
      return true;
    }
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
      *timed_out = true;
      return false;
    }
    pollfd p{fd, POLLIN, 0};
    int r = ::poll(&p, 1, static_cast<int>(left.count()));
    if (r == 0) continue;
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    char tmp[4096];
    ssize_t n = ::read(fd, tmp, sizeof tmp);
    if (n <= 0) return false;
    buf.append(tmp, static_cast<size_t>(n));
  }
}

// Reads the next ack line, consuming reader reports on the way (phase 2.3):
// "R <n>" updates *reads, "X <what>" is a torn read and goes into *torn.
bool ReadAck(int fd, std::string& buf, std::string& line, std::chrono::steady_clock::time_point deadline,
             bool* timed_out, uint64_t* reads, std::vector<std::string>* torn) {
  for (;;) {
    if (!ReadLine(fd, buf, line, deadline, timed_out)) return false;
    if (!line.empty() && line[0] == 'R') {
      *reads = std::max<uint64_t>(*reads, std::strtoull(line.c_str() + 2, nullptr, 10));
    } else if (!line.empty() && line[0] == 'X') {
      torn->push_back("TORN READ: " + line.substr(2));
    } else {
      return true;
    }
  }
}

bool WriteAll(int fd, const std::string& s) {
  size_t off = 0;
  while (off < s.size()) {
    ssize_t w = ::write(fd, s.data() + off, s.size() - off);
    if (w < 0) return false;  // EPIPE: the child is gone
    off += static_cast<size_t>(w);
  }
  return true;
}

int Reap(pid_t pid) {
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return status;
}

enum class State : uint8_t { kPresent, kDeleted, kMaybeInsert, kMaybeDelete };

uint64_t DirBytes(const std::string& dir) {
  std::string cmd = "du -sb '" + dir + "' 2>/dev/null";
  FILE* p = ::popen(cmd.c_str(), "r");
  unsigned long long n = 0;
  if (p) {
    if (std::fscanf(p, "%llu", &n) != 1) n = 0;
    ::pclose(p);
  }
  return n;
}

}  // namespace

int main(int argc, char** argv) {
  ::signal(SIGPIPE, SIG_IGN);
  Args a = Parse(argc, argv);
  std::mt19937_64 rng(a.seed);

  std::vector<std::string> points;
  if (!a.points_file.empty()) {
    std::ifstream pf(a.points_file);
    for (std::string l; std::getline(pf, l);)
      if (!l.empty() && l[0] != '#') points.push_back(l);
  }

  std::ofstream csv(a.out);
  csv << "trial,stratum,ops_acked,in_flight,killed_by,recovery_ms,dir_bytes,live,reads_checked,failures\n";

  std::unordered_map<uint64_t, State> ledger;
  std::vector<uint64_t> present_ids;  // candidates for deletes (may hold stale ids; filtered on use)
  uint64_t next_id = 1;
  int failed_trials = 0;
  uint64_t total_acks = 0, total_reads = 0;

  for (int t = 0; t < a.trials; ++t) {
    // ---- choose the kill ----------------------------------------------------
    std::string stratum = "random", kill_at;
    if (!points.empty() && std::uniform_real_distribution<>(0, 1)(rng) < a.point_fraction) {
      const std::string& pt = points[rng() % points.size()];
      int nth = 1 + static_cast<int>(rng() % 20);
      kill_at = pt + ":" + std::to_string(nth);
      stratum = "point:" + pt;
    }
    // "on-ack" stratum: kill the instant the N-th ack arrives, before the next
    // request. This is the window an ack-before-flush bug lives in: the client
    // has been told "durable" and the machine dies right then.
    uint64_t kill_on_ack = 0;
    if (kill_at.empty() && std::uniform_real_distribution<>(0, 1)(rng) < a.ack_kill_fraction) {
      kill_on_ack = 1 + rng() % 300;
      stratum = "on-ack";
    }
    int kill_ms = kill_on_ack ? a.max_ms * 20 : kill_at.empty() ? 1 + static_cast<int>(rng() % static_cast<uint64_t>(a.max_ms)) : a.max_ms * 5;

    // ---- drive writes until the kill ---------------------------------------
    Child c = Spawn(a, "serve", kill_at);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kill_ms);
    std::string rbuf, line;
    uint64_t acked = 0;
    bool in_flight = false;
    uint64_t flight_id = 0;
    char flight_op = 0;
    std::string killed_by = "harness";
    std::vector<std::string> errors;
    uint64_t reads = 0;  // reads the killee's reader threads checked (D3)

    for (;;) {
      // pick an op
      char op = 'I';
      uint64_t id = 0;
      double u = std::uniform_real_distribution<>(0, 1)(rng);
      if (u < a.checkpoint_p) {
        op = 'C';
      } else if (u < a.checkpoint_p + a.delete_p) {
        while (!present_ids.empty()) {
          size_t i = rng() % present_ids.size();
          uint64_t cand = present_ids[i];
          present_ids[i] = present_ids.back();
          present_ids.pop_back();
          if (ledger[cand] == State::kPresent) {
            op = 'D';
            id = cand;
            break;
          }
        }
      }
      if (op == 'I') id = next_id++;

      std::string req = op == 'C' ? "C\n" : std::string(1, op) + " " + std::to_string(id) + "\n";
      // Mark in flight BEFORE sending: once bytes leave, the child may apply it.
      in_flight = true;
      flight_op = op;
      flight_id = id;
      if (op == 'I') ledger[id] = State::kMaybeInsert;
      if (op == 'D') ledger[id] = State::kMaybeDelete;
      if (!WriteAll(c.to, req)) {
        killed_by = "self";
        break;
      }
      bool timed_out = false;
      if (!ReadAck(c.from, rbuf, line, deadline, &timed_out, &reads, &errors)) {
        if (!timed_out) killed_by = "self";
        break;
      }
      if (line == "A") {
        ++acked;
        in_flight = false;
        if (op == 'I') {
          ledger[id] = State::kPresent;
          present_ids.push_back(id);
        }
        if (op == 'D') ledger[id] = State::kDeleted;
        if (kill_on_ack && acked == kill_on_ack) break;
      } else {
        errors.push_back("op " + std::string(1, op) + " " + std::to_string(id) + ": " + line);
        // A refused op must not have happened; treat it as maybe and let verify decide.
        in_flight = false;
        break;
      }
    }
    ::kill(c.pid, SIGKILL);  // no-op if it already died at a test point
    int st = Reap(c.pid);
    ::close(c.to);
    ::close(c.from);
    if (killed_by == "self" && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) killed_by = "test_point";
    else if (killed_by == "self") errors.push_back("killee exited on its own, status " + std::to_string(st));
    if (!kill_at.empty() && killed_by != "test_point") stratum += "(missed)";
    total_acks += acked;
    total_reads += reads;

    // ---- power loss: drop everything that was not fsynced -------------------
    if (!a.lazyfs_fifo.empty()) {
      // Open the completion fifo for reading *before* asking for the fault.
      // LazyFS writes "finished" to it once; if no reader has it open at that
      // moment the write fails with EPIPE and the message is lost (seen at
      // trial 77 of a 100-trial run, 2026-12-14). Opening it after sending
      // the command left that window open.
      int dfd = -1;
      if (!a.lazyfs_done_fifo.empty()) dfd = ::open(a.lazyfs_done_fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      // O_NONBLOCK: if LazyFS is not running there is no reader, open fails
      // with ENXIO, and the run stops instead of hanging forever.
      int ffd = ::open(a.lazyfs_fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
      if (ffd < 0 || !WriteAll(ffd, "lazyfs::clear-cache\n")) {
        std::fprintf(stderr, "cannot reach LazyFS at %s: %s\n", a.lazyfs_fifo.c_str(), std::strerror(errno));
        return 2;
      }
      ::close(ffd);
      // clear-cache is asynchronous; LazyFS writes "finished::clear-cache" to
      // fifo_path_completed when done. Checking before that would be a race.
      if (!a.lazyfs_done_fifo.empty()) {
        std::string dbuf, msg;
        bool to = false;
        if (dfd < 0 || !ReadLine(dfd, dbuf, msg, std::chrono::steady_clock::now() + std::chrono::seconds(30), &to)) {
          std::fprintf(stderr, "LazyFS did not confirm clear-cache within 30 s\n");
          return 2;
        }
        ::close(dfd);
        if (msg.find("clear-cache") == std::string::npos) errors.push_back("lazyfs said: " + msg);
      }
    }

    // ---- recover and check ---------------------------------------------------
    Child v = Spawn(a, "verify", "");
    ::close(v.to);
    std::unordered_map<uint64_t, bool> live;  // id -> bytes match
    double recovery_ms = -1;
    uint64_t reported_size = 0;
    bool got_size = false;
    std::string vbuf;
    auto vdeadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    bool to = false;
    while (ReadLine(v.from, vbuf, line, vdeadline, &to)) {
      std::istringstream ls(line);
      char tag;
      ls >> tag;
      if (tag == 'T') {
        long long ns;
        ls >> ns;
        recovery_ms = static_cast<double>(ns) / 1e6;
      } else if (tag == 'L') {
        uint64_t id;
        int ok;
        ls >> id >> ok;
        live[id] = ok == 1;
      } else if (tag == 'N') {
        ls >> reported_size;
        got_size = true;
      }
    }
    int vst = Reap(v.pid);
    ::close(v.from);
    if (!WIFEXITED(vst) || WEXITSTATUS(vst) != 0 || !got_size)
      errors.push_back("recovery failed (verify exit status " + std::to_string(vst) + ")");
    if (got_size && reported_size != live.size())
      errors.push_back("Size()=" + std::to_string(reported_size) + " but ForEachId saw " + std::to_string(live.size()));

    for (auto& [id, ok] : live) {
      auto it = ledger.find(id);
      if (it == ledger.end()) errors.push_back("invented id " + std::to_string(id));
      else if (!ok) errors.push_back("corrupt record id " + std::to_string(id));
    }
    for (auto& [id, s] : ledger) {
      bool here = live.count(id) != 0;
      switch (s) {
        case State::kPresent:
          if (!here) {
            errors.push_back("LOST confirmed insert id " + std::to_string(id));
            s = State::kDeleted;  // report each loss once, in the trial that caused it
          }
          break;
        case State::kDeleted:
          if (here) {
            errors.push_back("confirmed delete undone, id " + std::to_string(id));
            s = State::kPresent;
            present_ids.push_back(id);
          }
          break;
        case State::kMaybeInsert:
          s = here ? State::kPresent : State::kDeleted;  // resolve; "deleted" == absent
          if (here) present_ids.push_back(id);
          break;
        case State::kMaybeDelete:
          s = here ? State::kPresent : State::kDeleted;
          if (here) present_ids.push_back(id);
          break;
      }
    }

    if (!errors.empty()) ++failed_trials;
    csv << t << ',' << stratum << ',' << acked << ','
        << (in_flight ? std::string(1, flight_op) + std::to_string(flight_id) : "-") << ',' << killed_by << ','
        << recovery_ms << ',' << DirBytes(a.dir) << ',' << live.size() << ',' << reads << ',' << errors.size() << '\n';
    csv.flush();
    std::printf("trial %3d  %-36s acked=%-6llu live=%-7zu recovery=%.2fms  %s\n", t, stratum.c_str(),
                static_cast<unsigned long long>(acked), live.size(), recovery_ms,
                errors.empty() ? "ok" : "FAIL");
    for (size_t i = 0; i < errors.size() && i < 10; ++i) std::printf("    %s\n", errors[i].c_str());
    if (errors.size() > 10) std::printf("    ... %zu more\n", errors.size() - 10);
    std::fflush(stdout);
  }

  std::printf("\n%d/%d trials failed, %llu confirmed ops checked. Seed %llu. Results: %s\n", failed_trials,
              a.trials, static_cast<unsigned long long>(total_acks), static_cast<unsigned long long>(a.seed),
              a.out.c_str());
  if (total_reads)
    std::printf("Concurrent reads checked during writes (D3): %llu; any torn read fails its trial.\n",
                static_cast<unsigned long long>(total_reads));
  if (failed_trials == 0)
    std::printf("0 failures in %d trials bounds the per-trial failure rate below %.1f%% at 95%% confidence.\n",
                a.trials, 300.0 / a.trials);
  return failed_trials == 0 ? 0 : 1;
}
