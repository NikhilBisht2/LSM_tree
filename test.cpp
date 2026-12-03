#include <cassert>
#include <iostream>
#include <random>
#include "lsm.hpp"
using namespace lsm;

static std::string tmpdir(const char* n) {
  auto p = fs::temp_directory_path() / n;
  fs::remove_all(p);
  return p.string();
}
// "Crash": drop the DB without any shutdown work. ~DB never flushes the memtable, so the
// WAL on disk is exactly what a killed process would leave behind. File handles are
// released, which also keeps Windows happy (it can't truncate/delete files still open).
static void crash(std::unique_ptr<DB>& db) { db.reset(); }
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; std::exit(1);} } while (0)

static Options small() {
  Options o;
  o.memtable_bytes = 2048; o.l0_compaction_trigger = 3;
  o.level_base_bytes = 8192; o.target_file_bytes = 4096;
  return o;
}

static void check_matches(DB& db, const std::map<std::string, std::string>& oracle, int keyspace) {
  for (int i = 0; i < keyspace; i++) {
    std::string k = "key" + std::to_string(i), v;
    auto it = oracle.find(k);
    bool found = db.Get(k, &v);
    CHECK(found == (it != oracle.end()));
    if (found) CHECK(v == it->second);
  }
  auto all = db.Scan("", "");
  CHECK(all.size() == oracle.size());
  size_t i = 0;
  for (auto& [k, v] : oracle) { CHECK(all[i].first == k && all[i].second == v); i++; }
}

void test_basic() {
  auto db = DB::Open(tmpdir("lsm_basic"));
  db->Put("a", "1"); db->Put("b", "2"); db->Put("a", "3");
  std::string v;
  CHECK(db->Get("a", &v) && v == "3");
  db->Delete("b");
  CHECK(!db->Get("b", &v));
  CHECK(!db->Get("zzz", &v));
  db->Flush();                                   // now served from an SSTable
  CHECK(db->Get("a", &v) && v == "3");
  CHECK(!db->Get("b", &v));                      // tombstone persisted
  std::cout << "basic ok\n";
}

void test_fuzz_compaction_and_recovery() {
  std::string dir = tmpdir("lsm_fuzz");
  std::map<std::string, std::string> oracle;
  std::mt19937 rng(42);
  const int KS = 600;
  {
    auto db = DB::Open(dir, small());
    for (int i = 0; i < 20000; i++) {
      std::string k = "key" + std::to_string(rng() % KS);
      if (rng() % 4 == 0) { db->Delete(k); oracle.erase(k); }
      else { std::string v = "val" + std::to_string(i); db->Put(k, v); oracle[k] = v; }
    }
    check_matches(*db, oracle, KS);
    CHECK(db->NumFiles(1) + db->NumFiles(2) > 0);   // compaction actually ran
    std::cout << db->Stats();
    db->CompactAll();
    check_matches(*db, oracle, KS);
  }
  { auto db = DB::Open(dir, small()); check_matches(*db, oracle, KS); }   // clean reopen
  std::cout << "fuzz+compaction+reopen ok\n";
}

void test_crash_recovery() {
  std::string dir = tmpdir("lsm_crash");
  std::map<std::string, std::string> oracle;
  Options o; o.memtable_bytes = 1 << 20;            // never flushes: data lives only in the WAL
  {
    auto db = DB::Open(dir, o);
    for (int i = 0; i < 500; i++) { std::string k = "key" + std::to_string(i); db->Put(k, "v" + k); oracle[k] = "v" + k; }
    db->Delete("key7"); oracle.erase("key7");
    crash(db);                                      // no flush, no clean shutdown
  }
  { auto db = DB::Open(dir, o); check_matches(*db, oracle, 500); }
  std::cout << "crash recovery (WAL replay) ok\n";
}

void test_torn_wal_tail() {
  std::string dir = tmpdir("lsm_torn");
  Options o; o.memtable_bytes = 1 << 20;
  {
    auto db = DB::Open(dir, o);
    for (int i = 0; i < 100; i++) db->Put("k" + std::to_string(i), "v");
    crash(db);
  }
  fs::path wal;
  for (auto& e : fs::directory_iterator(dir)) if (e.path().extension() == ".wal") wal = e.path();
  fs::resize_file(wal, fs::file_size(wal) - 5);     // tear the last record mid-write
  auto db = DB::Open(dir, o);
  std::string v;
  CHECK(db->Get("k0", &v) && db->Get("k98", &v));
  CHECK(!db->Get("k99", &v));                       // torn record discarded, rest intact
  db->Put("after", "ok");
  CHECK(db->Get("after", &v));
  std::cout << "torn WAL tail ok\n";
}

void test_orphan_cleanup() {
  std::string dir = tmpdir("lsm_orphan");
  { auto db = DB::Open(dir); db->Put("x", "1"); db->Flush(); }
  // simulate crash after writing an SSTable but before the manifest commit
  { std::ofstream(fs::path(dir) / "999999.sst") << "garbage"; }
  auto db = DB::Open(dir);
  std::string v;
  CHECK(db->Get("x", &v) && v == "1");
  CHECK(!fs::exists(fs::path(dir) / "999999.sst"));
  std::cout << "orphan SSTable cleanup ok\n";
}

int main() {
  test_basic();
  test_fuzz_compaction_and_recovery();
  test_crash_recovery();
  test_torn_wal_tail();
  test_orphan_cleanup();
  std::cout << "ALL TESTS PASSED\n";
}
