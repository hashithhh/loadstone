// lodestone_server: serves one store over HTTP/1.1 + JSON (docs/api.md).
//
//   lodestone_server --dir DIR --dim D [--metric l2|ip] [--host 127.0.0.1]
//                    [--port 7070] [--threads N]
//
// Binds to 127.0.0.1 by default: there is no authentication or TLS, so only
// expose it beyond localhost behind something that adds them.
// SIGINT/SIGTERM stop accepting requests, wait for running ones, then Close().
#include <httplib.h>
#include <signal.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "http_api.h"
#include "lodestone/store.h"

namespace {

[[noreturn]] void Usage(const char* argv0) {
  std::fprintf(stderr,
               "usage: %s --dir DIR --dim D [--metric l2|ip] [--host H] [--port P] [--threads N]\n", argv0);
  std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir, host = "127.0.0.1", metric = "l2";
  uint32_t dim = 0, threads = 0;
  int port = 7070;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string k = argv[i], v = argv[i + 1];
    if (k == "--dir") dir = v;
    else if (k == "--dim") dim = static_cast<uint32_t>(std::stoul(v));
    else if (k == "--metric") metric = v;
    else if (k == "--host") host = v;
    else if (k == "--port") port = std::stoi(v);
    else if (k == "--threads") threads = static_cast<uint32_t>(std::stoul(v));
    else Usage(argv[0]);
  }
  if (argc % 2 == 0 || dir.empty() || dim == 0 || (metric != "l2" && metric != "ip")) Usage(argv[0]);

  // Block the stop signals in every thread; one thread waits for them.
  sigset_t stop;
  sigemptyset(&stop);
  sigaddset(&stop, SIGINT);
  sigaddset(&stop, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &stop, nullptr);

  lodestone::Options opts;
  opts.dim = dim;
  opts.metric = metric == "l2" ? lodestone::Metric::kL2 : lodestone::Metric::kInnerProduct;
  std::unique_ptr<lodestone::Store> store;
  if (auto s = lodestone::Store::Open(dir, opts, &store); !s.ok()) {
    std::fprintf(stderr, "open %s: %s\n", dir.c_str(), s.ToString().c_str());
    return 1;
  }

  httplib::Server svr;
  if (threads > 0) svr.new_task_queue = [threads] { return new httplib::ThreadPool(threads); };
  lodestone::server::ApiOptions api;
  api.dim = dim;
  api.metric = opts.metric;
  lodestone::server::RegisterRoutes(svr, *store, api);

  std::thread waiter([&] {
    int sig = 0;
    sigwait(&stop, &sig);
    std::fprintf(stderr, "signal %d: stopping\n", sig);
    svr.stop();
  });

  if (!svr.bind_to_port(host, port)) {
    std::fprintf(stderr, "cannot bind %s:%d\n", host.c_str(), port);
    pthread_kill(waiter.native_handle(), SIGTERM);
    waiter.join();
    return 1;
  }
  std::fprintf(stderr, "lodestone_server: %s (dim %u, %s), %zu live, listening on %s:%d\n", dir.c_str(), dim,
               metric.c_str(), static_cast<size_t>(store->Size()), host.c_str(), port);
  svr.listen_after_bind();
  waiter.join();
  const auto s = store->Close();
  if (!s.ok()) {
    std::fprintf(stderr, "close: %s\n", s.ToString().c_str());
    return 1;
  }
  return 0;
}
