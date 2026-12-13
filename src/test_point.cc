#ifdef LODESTONE_TEST_POINTS
#include "lodestone/test_point.h"

#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

namespace lodestone::testpoint {
namespace {

struct Config {
  std::string target;
  long nth = 1;
  long seen = 0;
  std::mutex mu;
  std::set<std::string> logged;
  FILE* log = nullptr;

  Config() {
    if (const char* e = std::getenv("LODESTONE_KILL_AT")) {
      target = e;
      if (auto c = target.rfind(':'); c != std::string::npos) {
        nth = std::strtol(target.c_str() + c + 1, nullptr, 10);
        target.resize(c);
        if (nth < 1) nth = 1;
      }
    }
    if (const char* p = std::getenv("LODESTONE_TEST_POINT_LOG")) log = std::fopen(p, "a");
  }
};

Config& Cfg() {
  static Config c;
  return c;
}

}  // namespace

void Hit(const char* name) {
  Config& c = Cfg();
  std::lock_guard<std::mutex> lk(c.mu);
  if (c.log && c.logged.insert(name).second) {
    std::fprintf(c.log, "%s\n", name);
    std::fflush(c.log);
  }
  if (!c.target.empty() && c.target == name && ++c.seen == c.nth) {
    ::kill(::getpid(), SIGKILL);
    ::pause();
  }
}

}  // namespace lodestone::testpoint
#endif
