// Micro-benchmarks for the LSM engine (db_bench style).
//   ./lsm_bench [--num=200000] [--value_size=100] [--sync_num=1000] [--dir=/tmp/lsm_bench]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
#include "lsm.hpp"
using namespace lsm;
using Clock = std::chrono::steady_clock;

static std::string key_of(uint64_t i) {
  char b[24];
  std::snprintf(b, sizeof b, "key%016llu", (unsigned long long)i);
  return b;
}

struct Result { double secs; std::vector<double> lat_us; };

template <class F>
static Result run(size_t n, bool track_latency, F&& op) {
  Result r;
  if (track_latency) r.lat_us.reserve(n);
  auto t0 = Clock::now();
  for (size_t i = 0; i < n; i++) {
    if (track_latency) {
      auto a = Clock::now();
      op(i);
      r.lat_us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - a).count());
    } else op(i);
  }
  r.secs = std::chrono::duration<double>(Clock::now() - t0).count();
  return r;
}

static void report(const char* name, size_t n, size_t bytes_per_op, Result& r) {
  double ops = n / r.secs, mbs = ops * bytes_per_op / 1048576.0;
  std::printf("%-14s %10.0f ops/s %8.2f MB/s  %7.3f s", name, ops, mbs, r.secs);
  if (!r.lat_us.empty()) {
    std::sort(r.lat_us.begin(), r.lat_us.end());
    auto pct = [&](double p) { return r.lat_us[std::min(r.lat_us.size() - 1, (size_t)(p * r.lat_us.size()))]; };
    std::printf("   p50 %.1f us  p99 %.1f us  max %.0f us", pct(0.50), pct(0.99), r.lat_us.back());
  }
  std::printf("\n");
  std::fflush(stdout);
}

static size_t arg(int argc, char** argv, const char* name, size_t def) {
  std::string p = std::string("--") + name + "=";
  for (int i = 1; i < argc; i++)
    if (std::string(argv[i]).rfind(p, 0) == 0) return std::strtoull(argv[i] + p.size(), nullptr, 10);
  return def;
}
static std::string sarg(int argc, char** argv, const char* name, const std::string& def) {
  std::string p = std::string("--") + name + "=";
  for (int i = 1; i < argc; i++)
    if (std::string(argv[i]).rfind(p, 0) == 0) return argv[i] + p.size();
  return def;
}

int main(int argc, char** argv) {
  size_t N = arg(argc, argv, "num", 200000);
  size_t VS = arg(argc, argv, "value_size", 100);
  size_t SYNC_N = arg(argc, argv, "sync_num", 1000);
  std::string dir = sarg(argc, argv, "dir", (fs::temp_directory_path() / "lsm_bench").string());
  std::string value(VS, 'x');
  size_t op_bytes = 19 + VS;   // 19-byte key + value
  std::mt19937_64 rng(1234);

  std::printf("LSM bench: num=%zu key=19B value=%zuB (~%.1f MB logical) dir=%s\n\n", N, VS,
              N * op_bytes / 1048576.0, dir.c_str());

  // 1. sequential load
  fs::remove_all(dir);
  { auto db = DB::Open(dir); auto r = run(N, false, [&](size_t i) { db->Put(key_of(i), value); }); report("fillseq", N, op_bytes, r); }

  // 2. random load into a fresh DB
  fs::remove_all(dir);
  auto db = DB::Open(dir);
  { auto r = run(N, false, [&](size_t) { db->Put(key_of(rng() % N), value); }); report("fillrandom", N, op_bytes, r); }
  std::printf("%s\n", db->Stats().c_str());

  // 3. overwrite existing keys
  { auto r = run(N, false, [&](size_t) { db->Put(key_of(rng() % N), value); }); report("overwrite", N, op_bytes, r); }

  // 4. point reads
  std::string v;
  size_t hits = 0;
  { auto r = run(N, true, [&](size_t) { hits += db->Get(key_of(rng() % N), &v); }); report("readrandom", N, op_bytes, r);
    std::printf("               (%.1f%% of keys found)\n", 100.0 * hits / N); }
  // 5. reads for absent keys: mostly answered by bloom filters without disk reads
  { auto r = run(N, true, [&](size_t) { db->Get(key_of(N + rng() % N), &v); }); report("readmissing", N, op_bytes, r); }
  // 6. range scan
  { size_t cnt = 0;
    auto r = run(1, false, [&](size_t) { cnt = db->Scan("", "").size(); });
    Result rr{r.secs, {}}; report("scan(all)", cnt ? cnt : 1, op_bytes, rr); }

  // 7. deletes (tombstones)
  { auto r = run(N / 2, false, [&](size_t) { db->Delete(key_of(rng() % N)); }); report("deleterandom", N / 2, 19, r); }

  // 8. full compaction
  { auto r = run(1, false, [&](size_t) { db->CompactAll(); });
    std::printf("%-14s %10s        %8s  %7.3f s\n%s\n", "compact_all", "", "", r.secs, db->Stats().c_str()); }

  // 9. reopen time (manifest load + WAL replay)
  db.reset();
  { auto t0 = Clock::now(); db = DB::Open(dir);
    std::printf("%-14s %10s        %8s  %7.3f s\n", "reopen", "", "", std::chrono::duration<double>(Clock::now() - t0).count()); }
  db.reset();

  // 10. durable writes (fsync per op)
  fs::remove_all(dir);
  { Options o; o.sync_wal = true; auto d = DB::Open(dir, o);
    auto r = run(SYNC_N, true, [&](size_t i) { d->Put(key_of(i), value); }); report("fillsync", SYNC_N, op_bytes, r); }

  fs::remove_all(dir);
}
