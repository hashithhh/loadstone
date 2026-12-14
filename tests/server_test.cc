// HTTP API (phase 4.1, ADR-019, docs/api.md): every route, every error shape,
// durability of a 200 across a restart, and concurrent clients (run under TSan
// in CI like the rest of the suite).
#include <gtest/gtest.h>
#include <httplib.h>

#include <atomic>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "http_api.h"
#include "lodestone/store.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace lodestone::server {
namespace {

constexpr uint32_t kDim = 4;

std::vector<float> Vec(float x) { return {x, x + 1, x + 2, x + 3}; }

class ServerTest : public ::testing::Test {
 protected:
  fs::path dir_;
  std::unique_ptr<Store> store_;
  std::unique_ptr<httplib::Server> svr_;
  std::thread loop_;
  int port_ = 0;

  void SetUp() override {
    dir_ = fs::temp_directory_path() /
           ("lodestone-server-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
    fs::remove_all(dir_);
    Start();
  }
  void TearDown() override {
    Stop();
    fs::remove_all(dir_);
  }

  void Start() {
    Options o;
    o.dim = kDim;
    ASSERT_TRUE(Store::Open(dir_.string(), o, &store_).ok());
    svr_ = std::make_unique<httplib::Server>();
    ApiOptions api;
    api.dim = kDim;
    api.max_k = 100;
    api.max_body_bytes = 1 << 16;
    RegisterRoutes(*svr_, *store_, api);
    port_ = svr_->bind_to_any_port("127.0.0.1");
    ASSERT_GT(port_, 0);
    loop_ = std::thread([this] { svr_->listen_after_bind(); });
    svr_->wait_until_ready();
  }
  void Stop() {
    if (!svr_) return;
    svr_->stop();
    loop_.join();
    svr_.reset();
    EXPECT_TRUE(store_->Close().ok());
    store_.reset();
  }

  httplib::Client Client() const { return httplib::Client("127.0.0.1", port_); }

  static json Body(const httplib::Result& r) { return json::parse(r->body); }

  void Put(uint64_t id, std::vector<float> v, const std::string& meta_b64 = "") {
    json b{{"vector", v}};
    if (!meta_b64.empty()) b["metadata"] = meta_b64;
    auto r = Client().Put("/v1/vectors/" + std::to_string(id), b.dump(), "application/json");
    ASSERT_TRUE(r) << httplib::to_string(r.error());
    ASSERT_EQ(r->status, 200) << r->body;
  }
};

TEST(Base64, RoundTripsEveryLength) {
  for (size_t n = 0; n < 40; ++n) {
    std::string raw;
    for (size_t i = 0; i < n; ++i) raw.push_back(static_cast<char>((i * 37 + 11) & 0xff));
    const std::string enc = Base64Encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
    std::string dec;
    ASSERT_TRUE(Base64Decode(enc, &dec)) << n;
    EXPECT_EQ(dec, raw) << n;
  }
  std::string out;
  EXPECT_EQ(Base64Encode(reinterpret_cast<const uint8_t*>("hello"), 5), "aGVsbG8=");
  EXPECT_FALSE(Base64Decode("aGVsbG8", &out));    // length not a multiple of 4
  EXPECT_FALSE(Base64Decode("aGV*bG8=", &out));   // bad character
  EXPECT_FALSE(Base64Decode("aG=sbG8=", &out));   // data after padding
  EXPECT_FALSE(Base64Decode("aGVs=G8=", &out));   // padding not at the end
}

TEST_F(ServerTest, HealthAndStats) {
  auto r = Client().Get("/healthz");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 200);
  Put(1, Vec(0));
  r = Client().Get("/v1/stats");
  ASSERT_TRUE(r);
  EXPECT_EQ(Body(r), (json{{"dim", kDim}, {"metric", "l2"}, {"size", 1}}));
}

TEST_F(ServerTest, PutGetDeleteRoundTrip) {
  Put(42, Vec(1.5f), "aGVsbG8=");
  auto r = Client().Get("/v1/vectors/42");
  ASSERT_TRUE(r);
  ASSERT_EQ(r->status, 200);
  const json b = Body(r);
  EXPECT_EQ(b["id"], 42);
  EXPECT_EQ(b["vector"].get<std::vector<float>>(), Vec(1.5f));
  EXPECT_EQ(b["metadata"], "aGVsbG8=");

  Put(42, Vec(9));  // upsert replaces, metadata becomes empty (ADR-007)
  r = Client().Get("/v1/vectors/42");
  EXPECT_EQ(Body(r)["vector"].get<std::vector<float>>(), Vec(9));
  EXPECT_EQ(Body(r)["metadata"], "");

  r = Client().Delete("/v1/vectors/42");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 200);
  r = Client().Get("/v1/vectors/42");
  EXPECT_EQ(r->status, 404);
  EXPECT_EQ(Body(r)["error"]["code"], "not_found");
  r = Client().Delete("/v1/vectors/42");
  EXPECT_EQ(r->status, 404);
}

TEST_F(ServerTest, MaxU64IdRoundTrips) {
  Put(18446744073709551615ull, Vec(0));
  auto r = Client().Get("/v1/vectors/18446744073709551615");
  ASSERT_EQ(r->status, 200);
  EXPECT_EQ(Body(r)["id"].get<uint64_t>(), 18446744073709551615ull);
}

TEST_F(ServerTest, SearchNearestFirstAndExactAgrees) {
  for (uint64_t id = 1; id <= 50; ++id) Put(id, Vec(static_cast<float>(id)));
  for (bool exact : {false, true}) {
    json q{{"vector", Vec(10.2f)}, {"k", 3}, {"ef", 32}, {"exact", exact}};
    auto r = Client().Post("/v1/search", q.dump(), "application/json");
    ASSERT_TRUE(r);
    ASSERT_EQ(r->status, 200) << r->body;
    const json hits = Body(r)["hits"];
    ASSERT_EQ(hits.size(), 3u);
    EXPECT_EQ(hits[0]["id"], 10);
    EXPECT_EQ(hits[1]["id"], 11);
    EXPECT_EQ(hits[2]["id"], 9);
    EXPECT_LE(hits[0]["distance"].get<float>(), hits[1]["distance"].get<float>());
  }
}

TEST_F(ServerTest, BadRequestsAre400WithJsonError) {
  auto c = Client();
  struct Case {
    std::string method, path, body;
  } cases[] = {
      {"PUT", "/v1/vectors/1", R"({"vector":[1,2,3]})"},                   // wrong dim
      {"PUT", "/v1/vectors/1", R"({"vector":[1,2,3,"x"]})"},               // not a number
      {"PUT", "/v1/vectors/1", R"({"vector":[1,2,3,1e300]})"},             // not a float
      {"PUT", "/v1/vectors/1", R"({"vector":[1,2,3,4],"metadata":"%%"})"}, // bad base64
      {"PUT", "/v1/vectors/1", R"([1,2,3,4])"},                            // not an object
      {"PUT", "/v1/vectors/1", R"({"vector":)"},                           // not JSON
      {"PUT", "/v1/vectors/-1", R"({"vector":[1,2,3,4]})"},                // negative id
      {"PUT", "/v1/vectors/18446744073709551616", R"({"vector":[1,2,3,4]})"},  // > u64
      {"PUT", "/v1/vectors/1x", R"({"vector":[1,2,3,4]})"},
      {"POST", "/v1/search", R"({"vector":[1,2,3,4],"k":0})"},
      {"POST", "/v1/search", R"({"vector":[1,2,3,4],"k":101})"},
      {"POST", "/v1/search", R"({"vector":[1,2,3,4],"k":2.5})"},
      {"POST", "/v1/search", R"({"vector":[1,2,3,4],"exact":"yes"})"},
      {"POST", "/v1/search", R"({"k":3})"},
  };
  for (const auto& t : cases) {
    auto r = t.method == "PUT" ? c.Put(t.path, t.body, "application/json")
                               : c.Post(t.path, t.body, "application/json");
    ASSERT_TRUE(r) << t.path;
    EXPECT_EQ(r->status, 400) << t.method << " " << t.path << " " << t.body << " -> " << r->body;
    EXPECT_EQ(Body(r)["error"]["code"], "invalid_argument") << t.body;
  }
  EXPECT_EQ(store_->Size(), 0u);  // nothing was written by any of them
}

TEST_F(ServerTest, UnknownRouteAndOversizedBody) {
  auto r = Client().Get("/v2/nothing");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 404);
  EXPECT_EQ(Body(r)["error"]["code"], "not_found");
  r = Client().Post("/v1/search", std::string(1 << 17, ' '), "application/json");
  ASSERT_TRUE(r);
  EXPECT_EQ(r->status, 413);
}

TEST_F(ServerTest, A200SurvivesRestart) {
  for (uint64_t id = 1; id <= 20; ++id) Put(id, Vec(static_cast<float>(id)), "AQID");
  auto r = Client().Post("/v1/checkpoint", "", "application/json");
  EXPECT_EQ(r->status, 200);
  for (uint64_t id = 21; id <= 30; ++id) Put(id, Vec(static_cast<float>(id)));  // WAL tail
  ASSERT_EQ(Client().Delete("/v1/vectors/5")->status, 200);
  Stop();
  Start();
  EXPECT_EQ(Body(Client().Get("/v1/stats"))["size"], 29);
  EXPECT_EQ(Client().Get("/v1/vectors/5")->status, 404);
  r = Client().Get("/v1/vectors/7");
  EXPECT_EQ(Body(r)["metadata"], "AQID");
  EXPECT_EQ(Body(Client().Get("/v1/vectors/30"))["vector"].get<std::vector<float>>(), Vec(30));
}

// Four writer clients and four reader clients at once. Each writer owns an id
// range; every search hit must be an id some writer has confirmed or is writing.
TEST_F(ServerTest, ConcurrentClients) {
  constexpr int kWriters = 4, kPerWriter = 40;
  std::atomic<int> failures{0};
  std::atomic<bool> done{false};
  std::vector<std::thread> ts;
  for (int w = 0; w < kWriters; ++w)
    ts.emplace_back([&, w] {
      auto c = Client();
      for (int i = 0; i < kPerWriter; ++i) {
        const uint64_t id = static_cast<uint64_t>(w * 1000 + i + 1);
        json b{{"vector", Vec(static_cast<float>(id))}};
        auto r = c.Put("/v1/vectors/" + std::to_string(id), b.dump(), "application/json");
        if (!r || r->status != 200) ++failures;
      }
    });
  for (int rd = 0; rd < 4; ++rd)
    ts.emplace_back([&] {
      auto c = Client();
      while (!done.load()) {
        json q{{"vector", Vec(2000.f)}, {"k", 5}};
        auto r = c.Post("/v1/search", q.dump(), "application/json");
        if (!r || r->status != 200) {
          ++failures;
          continue;
        }
        const json body = json::parse(r->body);  // a named object: the range-for below must not iterate a temporary
        for (const auto& h : body["hits"]) {
          const uint64_t id = h["id"].get<uint64_t>();
          const uint64_t w = (id - 1) / 1000, i = (id - 1) % 1000;
          if (w >= kWriters || i >= kPerWriter) ++failures;
        }
      }
    });
  for (int w = 0; w < kWriters; ++w) ts[static_cast<size_t>(w)].join();
  done = true;
  for (size_t i = kWriters; i < ts.size(); ++i) ts[i].join();
  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(store_->Size(), static_cast<uint64_t>(kWriters * kPerWriter));
}

}  // namespace
}  // namespace lodestone::server
