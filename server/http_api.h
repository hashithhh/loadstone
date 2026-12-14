// HTTP/1.1 + JSON front end over Store (phase 4.1, ADR-019).
//
// The protocol is documented in docs/api.md; keep the two in step. This layer
// adds no storage behaviour: every request maps to one Store call, and a 2xx
// on a write means exactly what OK from Store::Insert/Remove means (the
// covering fdatasync returned, ADR-010).
//
// Networking and JSON (cpp-httplib, nlohmann/json) are dependencies of this
// target only; the `lodestone` library stays dependency-free (ADR-001).
#pragma once

#include <cstdint>
#include <string>

#include "lodestone/store.h"

namespace httplib {
class Server;
}

namespace lodestone::server {

struct ApiOptions {
  uint32_t dim = 0;
  Metric metric = Metric::kL2;
  uint32_t max_k = 4096;                    // larger k is a 400
  uint32_t max_ef = 65536;                  // larger ef is a 400
  size_t max_body_bytes = 64ull << 20;      // larger bodies are a 413
};

// Registers every /v1 route and /healthz on `svr`, serving `store`.
// `store` must outlive `svr`'s listen loop.
void RegisterRoutes(httplib::Server& svr, Store& store, const ApiOptions& opts);

// HTTP status for a Store status (docs/api.md, "Errors").
int HttpStatus(const Status& s);
// Stable lowercase error code for the JSON body, e.g. "invalid_argument".
const char* ErrorCode(Status::Code c);

std::string Base64Encode(const uint8_t* data, size_t n);
// False on characters outside the standard alphabet or bad padding.
bool Base64Decode(const std::string& in, std::string* out);

}  // namespace lodestone::server
