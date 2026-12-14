#include "http_api.h"

#include <httplib.h>

#include <charconv>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <vector>

namespace lodestone::server {
namespace {

using nlohmann::json;

const char* MetricName(Metric m) { return m == Metric::kL2 ? "l2" : "ip"; }

void SendJson(httplib::Response& res, int status, const json& body) {
  res.status = status;
  res.set_content(body.dump(), "application/json");
}

void SendError(httplib::Response& res, int status, const char* code, const std::string& msg) {
  SendJson(res, status, json{{"error", {{"code", code}, {"message", msg}}}});
}

void SendStatus(httplib::Response& res, const Status& s) {
  SendError(res, HttpStatus(s), ErrorCode(s.code()), s.message());
}

// Decimal u64 only: no sign, no leading '+', no whitespace, no overflow.
bool ParseId(const std::string& s, uint64_t* id) {
  if (s.empty() || s.size() > 20) return false;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), *id);
  return ec == std::errc() && p == s.data() + s.size();
}

bool ParseBody(const httplib::Request& req, httplib::Response& res, json* out) {
  *out = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
  if (out->is_discarded() || !out->is_object()) {
    SendError(res, 400, "invalid_argument", "body must be a JSON object");
    return false;
  }
  return true;
}

// Reads `field` as an array of exactly `dim` finite numbers that fit a float.
bool ParseVector(const json& body, const char* field, uint32_t dim, std::vector<float>* v, std::string* err) {
  auto it = body.find(field);
  if (it == body.end() || !it->is_array()) {
    *err = std::string("'") + field + "' must be an array of numbers";
    return false;
  }
  if (it->size() != dim) {
    *err = std::string("'") + field + "' has " + std::to_string(it->size()) + " values, store dim is " +
           std::to_string(dim);
    return false;
  }
  v->resize(dim);
  for (uint32_t i = 0; i < dim; ++i) {
    const json& x = (*it)[i];
    if (!x.is_number()) {
      *err = std::string("'") + field + "'[" + std::to_string(i) + "] is not a number";
      return false;
    }
    const double d = x.get<double>();
    if (!std::isfinite(d) || std::fabs(d) > std::numeric_limits<float>::max()) {
      *err = std::string("'") + field + "'[" + std::to_string(i) + "] does not fit a finite float";
      return false;
    }
    (*v)[i] = static_cast<float>(d);
  }
  return true;
}

// Optional non-negative integer field with an upper bound.
bool ParseUint(const json& body, const char* field, uint32_t lo, uint32_t hi, uint32_t* out, std::string* err) {
  auto it = body.find(field);
  if (it == body.end()) return true;  // keep default
  if (!it->is_number_integer() || it->get<int64_t>() < lo || it->get<int64_t>() > hi) {
    *err = std::string("'") + field + "' must be an integer in [" + std::to_string(lo) + ", " + std::to_string(hi) +
           "]";
    return false;
  }
  *out = static_cast<uint32_t>(it->get<int64_t>());
  return true;
}

}  // namespace

int HttpStatus(const Status& s) {
  switch (s.code()) {
    case Status::Code::kOk: return 200;
    case Status::Code::kNotFound: return 404;
    case Status::Code::kInvalidArgument: return 400;
    case Status::Code::kBusy: return 409;
    case Status::Code::kNotImplemented: return 501;
    case Status::Code::kIOError: return 503;  // the store refuses writes after an I/O error
    case Status::Code::kCorruption: return 500;
  }
  return 500;
}

const char* ErrorCode(Status::Code c) {
  switch (c) {
    case Status::Code::kOk: return "ok";
    case Status::Code::kNotFound: return "not_found";
    case Status::Code::kInvalidArgument: return "invalid_argument";
    case Status::Code::kCorruption: return "corruption";
    case Status::Code::kIOError: return "io_error";
    case Status::Code::kBusy: return "busy";
    case Status::Code::kNotImplemented: return "not_implemented";
  }
  return "unknown";
}

std::string Base64Encode(const uint8_t* d, size_t n) {
  static const char* A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((n + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < n; i += 3) {
    const uint32_t v = (uint32_t(d[i]) << 16) | (uint32_t(d[i + 1]) << 8) | d[i + 2];
    out += A[v >> 18];
    out += A[(v >> 12) & 63];
    out += A[(v >> 6) & 63];
    out += A[v & 63];
  }
  if (i + 1 == n) {
    const uint32_t v = uint32_t(d[i]) << 16;
    out += A[v >> 18];
    out += A[(v >> 12) & 63];
    out += "==";
  } else if (i + 2 == n) {
    const uint32_t v = (uint32_t(d[i]) << 16) | (uint32_t(d[i + 1]) << 8);
    out += A[v >> 18];
    out += A[(v >> 12) & 63];
    out += A[(v >> 6) & 63];
    out += '=';
  }
  return out;
}

bool Base64Decode(const std::string& in, std::string* out) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  out->clear();
  if (in.size() % 4 != 0) return false;
  out->reserve(in.size() / 4 * 3);
  for (size_t i = 0; i < in.size(); i += 4) {
    const bool last = i + 4 == in.size();
    int v[4];
    int pad = 0;
    for (int j = 0; j < 4; ++j) {
      const char c = in[i + j];
      if (c == '=' && last && j >= 2) {
        v[j] = 0;
        ++pad;
        continue;
      }
      if (pad > 0) return false;  // data after padding
      v[j] = val(c);
      if (v[j] < 0) return false;
    }
    const uint32_t x = (uint32_t(v[0]) << 18) | (uint32_t(v[1]) << 12) | (uint32_t(v[2]) << 6) | uint32_t(v[3]);
    out->push_back(static_cast<char>(x >> 16));
    if (pad < 2) out->push_back(static_cast<char>((x >> 8) & 0xff));
    if (pad < 1) out->push_back(static_cast<char>(x & 0xff));
  }
  return true;
}

void RegisterRoutes(httplib::Server& svr, Store& store, const ApiOptions& o) {
  svr.set_payload_max_length(o.max_body_bytes);

  svr.Get("/healthz", [](const httplib::Request&, httplib::Response& res) { SendJson(res, 200, json{{"ok", true}}); });

  svr.Get("/v1/stats", [&store, o](const httplib::Request&, httplib::Response& res) {
    SendJson(res, 200, json{{"dim", o.dim}, {"metric", MetricName(o.metric)}, {"size", store.Size()}});
  });

  // Upsert (ADR-007). 200 = durable (ADR-010).
  svr.Put(R"(/v1/vectors/([^/]+))", [&store, o](const httplib::Request& req, httplib::Response& res) {
    uint64_t id;
    if (!ParseId(req.matches[1], &id)) return SendError(res, 400, "invalid_argument", "id must be a decimal u64");
    json body;
    if (!ParseBody(req, res, &body)) return;
    std::vector<float> vec;
    std::string err;
    if (!ParseVector(body, "vector", o.dim, &vec, &err)) return SendError(res, 400, "invalid_argument", err);
    std::string meta;
    if (auto it = body.find("metadata"); it != body.end() && !it->is_null()) {
      if (!it->is_string() || !Base64Decode(it->get<std::string>(), &meta))
        return SendError(res, 400, "invalid_argument", "'metadata' must be standard base64");
    }
    const Status s = store.Insert(
        id, vec, {reinterpret_cast<const uint8_t*>(meta.data()), meta.size()});
    if (!s.ok()) return SendStatus(res, s);
    SendJson(res, 200, json{{"id", id}});
  });

  svr.Get(R"(/v1/vectors/([^/]+))", [&store](const httplib::Request& req, httplib::Response& res) {
    uint64_t id;
    if (!ParseId(req.matches[1], &id)) return SendError(res, 400, "invalid_argument", "id must be a decimal u64");
    std::vector<float> vec;
    std::vector<uint8_t> meta;
    const Status s = store.Get(id, &vec, &meta);
    if (!s.ok()) return SendStatus(res, s);
    SendJson(res, 200, json{{"id", id}, {"vector", vec}, {"metadata", Base64Encode(meta.data(), meta.size())}});
  });

  svr.Delete(R"(/v1/vectors/([^/]+))", [&store](const httplib::Request& req, httplib::Response& res) {
    uint64_t id;
    if (!ParseId(req.matches[1], &id)) return SendError(res, 400, "invalid_argument", "id must be a decimal u64");
    const Status s = store.Remove(id);
    if (!s.ok()) return SendStatus(res, s);
    SendJson(res, 200, json{{"id", id}});
  });

  svr.Post("/v1/search", [&store, o](const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!ParseBody(req, res, &body)) return;
    std::vector<float> q;
    std::string err;
    if (!ParseVector(body, "vector", o.dim, &q, &err)) return SendError(res, 400, "invalid_argument", err);
    uint32_t k = 10;
    SearchParams p;
    if (!ParseUint(body, "k", 1, o.max_k, &k, &err) || !ParseUint(body, "ef", 1, o.max_ef, &p.ef, &err))
      return SendError(res, 400, "invalid_argument", err);
    if (auto it = body.find("exact"); it != body.end()) {
      if (!it->is_boolean()) return SendError(res, 400, "invalid_argument", "'exact' must be a boolean");
      p.exact = it->get<bool>();
    }
    std::vector<Hit> hits;
    const Status s = store.Search(q, k, p, &hits);
    if (!s.ok()) return SendStatus(res, s);
    json arr = json::array();
    for (const Hit& h : hits) arr.push_back(json{{"id", h.id}, {"distance", h.distance}});
    SendJson(res, 200, json{{"hits", std::move(arr)}});
  });

  svr.Post("/v1/checkpoint", [&store](const httplib::Request&, httplib::Response& res) {
    const Status s = store.Checkpoint();
    if (!s.ok()) return SendStatus(res, s);
    SendJson(res, 200, json{{"ok", true}});
  });

  svr.Post("/v1/compact", [&store](const httplib::Request&, httplib::Response& res) {
    const Status s = store.Compact();
    if (!s.ok()) return SendStatus(res, s);
    SendJson(res, 200, json{{"ok", true}});
  });

  // Anything else: JSON 404 instead of httplib's empty body.
  svr.set_error_handler([](const httplib::Request&, httplib::Response& res) {
    if (res.body.empty()) {
      const char* code = res.status == 404 ? "not_found" : res.status == 413 ? "payload_too_large" : "http_error";
      SendError(res, res.status, code, "HTTP " + std::to_string(res.status));
    }
  });
  svr.set_exception_handler([](const httplib::Request&, httplib::Response& res, std::exception_ptr) {
    SendError(res, 500, "internal", "unexpected exception");
  });
}

}  // namespace lodestone::server
