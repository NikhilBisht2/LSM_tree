// lsm.hpp - A small LSM-tree storage engine (header-only, C++17).
//
// Components: WAL (CRC-protected) -> MemTable -> SSTables (sparse index +
// bloom filter + footer) -> leveled compaction -> MANIFEST-based crash recovery.
// Concurrency model: one global mutex, flush/compaction run synchronously.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace lsm {
namespace fs = std::filesystem;

struct Options {
  size_t memtable_bytes = 4 << 20;       // flush memtable when it reaches this size
  size_t l0_compaction_trigger = 4;      // compact L0 -> L1 when L0 has this many files
  size_t level_base_bytes = 10 << 20;    // max size of L1; Ln = base * multiplier^(n-1)
  size_t level_multiplier = 10;
  size_t target_file_bytes = 2 << 20;    // compaction output file size
  int max_levels = 7;
  size_t index_interval = 16;            // one sparse-index entry per N keys
  int bloom_bits_per_key = 10;
  bool sync_wal = false;                 // fsync on every write (durable vs power loss)
};

namespace detail {

// ---------- encoding helpers (little-endian host assumed) ----------
inline void put32(std::string& s, uint32_t v) { char b[4]; std::memcpy(b, &v, 4); s.append(b, 4); }
inline void put64(std::string& s, uint64_t v) { char b[8]; std::memcpy(b, &v, 8); s.append(b, 8); }
inline uint32_t get32(const char* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t get64(const char* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }

inline uint32_t crc32(const char* d, size_t n) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t c = ~0u;
  for (size_t i = 0; i < n; i++) c = table[(c ^ (uint8_t)d[i]) & 0xFF] ^ (c >> 8);
  return ~c;
}

inline void sync_file(FILE* f) {
  std::fflush(f);
#ifdef _WIN32
  _commit(_fileno(f));
#else
  fsync(fileno(f));
#endif
}

// Best-effort delete of an obsolete file. Never throws: on Windows a file still held open
// (e.g. by another handle) can't be deleted, and an obsolete file is harmless - recovery
// discards orphan SSTables and WALs older than the manifest's log number on the next open.
inline void remove_quiet(const fs::path& p) {
  std::error_code ec;
  fs::remove(p, ec);
}

struct Entry {
  std::string key, value;
  bool deleted = false;
};

// entry layout: [type u8][klen u32][vlen u32][key][value]
inline void encode_entry(std::string& out, const std::string& k, const std::string& v, bool del) {
  out.push_back(del ? 1 : 0);
  put32(out, (uint32_t)k.size());
  put32(out, (uint32_t)v.size());
  out += k;
  out += v;
}
inline bool decode_entry(const char*& p, const char* end, Entry& e) {
  if (end - p < 9) return false;
  uint8_t t = (uint8_t)*p;
  uint32_t kl = get32(p + 1), vl = get32(p + 5);
  if ((size_t)(end - p - 9) < (size_t)kl + vl) return false;
  e.deleted = (t == 1);
  e.key.assign(p + 9, kl);
  e.value.assign(p + 9 + kl, vl);
  p += 9 + kl + vl;
  return true;
}

inline std::string read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

// ---------- Write-ahead log ----------
// record: [crc32 u32][len u32][payload = encoded entry]; crc covers payload.
class WalWriter {
 public:
  WalWriter(const std::string& path, bool sync) : sync_(sync) {
    f_ = std::fopen(path.c_str(), "ab");
    if (!f_) throw std::runtime_error("cannot open WAL " + path);
  }
  ~WalWriter() { if (f_) std::fclose(f_); }
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  void append(const std::string& k, const std::string& v, bool del) {
    std::string payload, rec;
    encode_entry(payload, k, v, del);
    put32(rec, crc32(payload.data(), payload.size()));
    put32(rec, (uint32_t)payload.size());
    rec += payload;
    if (std::fwrite(rec.data(), 1, rec.size(), f_) != rec.size())
      throw std::runtime_error("WAL write failed");
    if (sync_) sync_file(f_); else std::fflush(f_);   // always reaches the OS
  }

 private:
  FILE* f_ = nullptr;
  bool sync_;
};

// Replays valid records; stops at the first torn/corrupt record (crash tail).
inline std::vector<Entry> read_wal(const std::string& path) {
  std::vector<Entry> out;
  std::string d = read_file(path);
  const char* p = d.data();
  const char* end = p + d.size();
  while (end - p >= 8) {
    uint32_t crc = get32(p), len = get32(p + 4);
    if ((size_t)(end - p - 8) < len) break;                 // truncated payload
    if (crc32(p + 8, len) != crc) break;                    // corrupt payload
    const char* q = p + 8;
    Entry e;
    if (!decode_entry(q, q + len, e)) break;
    out.push_back(std::move(e));
    p += 8 + len;
  }
  return out;
}

// ---------- MemTable ----------
class MemTable {
 public:
  void put(const std::string& k, const std::string& v, bool del) {
    bytes_ += k.size() + v.size() + 16;
    map_[k] = {v, del};
  }
  // returns true if key is present (value may be a tombstone)
  bool get(const std::string& k, Entry& out) const {
    auto it = map_.find(k);
    if (it == map_.end()) return false;
    out = {k, it->second.first, it->second.second};
    return true;
  }
  bool empty() const { return map_.empty(); }
  size_t bytes() const { return bytes_; }
  void clear() { map_.clear(); bytes_ = 0; }
  const std::map<std::string, std::pair<std::string, bool>>& data() const { return map_; }

 private:
  std::map<std::string, std::pair<std::string, bool>> map_;
  size_t bytes_ = 0;
};

// ---------- Bloom filter ----------
struct Bloom {
  std::string bits;
  uint32_t k = 0;
  static uint64_t hash(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33;
    return h;
  }
  static Bloom build(const std::vector<uint64_t>& hs, int bpk) {
    Bloom b;
    size_t nbits = std::max<size_t>(64, hs.size() * (size_t)bpk);
    b.bits.assign((nbits + 7) / 8, 0);
    b.k = (uint32_t)std::clamp((int)(bpk * 0.69), 1, 30);
    for (uint64_t h : hs) b.add(h);
    return b;
  }
  void add(uint64_t h) {
    uint64_t nb = bits.size() * 8, d = (h >> 17) | (h << 47);
    for (uint32_t i = 0; i < k; i++) { uint64_t pos = (h + i * d) % nb; bits[pos >> 3] |= (char)(1 << (pos & 7)); }
  }
  bool may_contain(uint64_t h) const {
    if (bits.empty()) return true;
    uint64_t nb = bits.size() * 8, d = (h >> 17) | (h << 47);
    for (uint32_t i = 0; i < k; i++) {
      uint64_t pos = (h + i * d) % nb;
      if (!(bits[pos >> 3] & (1 << (pos & 7)))) return false;
    }
    return true;
  }
};

// ---------- SSTable ----------
// file: [data entries][index block][bloom block][footer 48B]
// index block: u32 n, n x ([u32 klen][key][u64 offset]), [u32 len][min], [u32 len][max]
// bloom block: u32 k, bits
// footer: index_off, index_size, bloom_off, bloom_size, num_entries, magic (u64 each)
constexpr uint64_t kMagic = 0x4C534D5353543031ULL;  // "LSMSST01"
constexpr size_t kFooter = 48;

class SSTWriter {
 public:
  explicit SSTWriter(const Options& o) : o_(o) {}
  void add(const Entry& e) {
    if (count_ == 0) min_ = e.key;
    max_ = e.key;
    if (count_ % o_.index_interval == 0) index_.emplace_back(e.key, buf_.size());
    encode_entry(buf_, e.key, e.value, e.deleted);
    hashes_.push_back(Bloom::hash(e.key));
    count_++;
  }
  size_t size() const { return buf_.size(); }
  uint64_t count() const { return count_; }

  void finish(const std::string& path) {
    uint64_t index_off = buf_.size();
    put32(buf_, (uint32_t)index_.size());
    for (auto& [k, off] : index_) { put32(buf_, (uint32_t)k.size()); buf_ += k; put64(buf_, off); }
    put32(buf_, (uint32_t)min_.size()); buf_ += min_;
    put32(buf_, (uint32_t)max_.size()); buf_ += max_;
    uint64_t index_size = buf_.size() - index_off;
    uint64_t bloom_off = buf_.size();
    Bloom b = Bloom::build(hashes_, o_.bloom_bits_per_key);
    put32(buf_, b.k);
    buf_ += b.bits;
    uint64_t bloom_size = buf_.size() - bloom_off;
    put64(buf_, index_off); put64(buf_, index_size);
    put64(buf_, bloom_off); put64(buf_, bloom_size);
    put64(buf_, count_); put64(buf_, kMagic);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("cannot create " + path);
    bool ok = std::fwrite(buf_.data(), 1, buf_.size(), f) == buf_.size();
    sync_file(f);
    std::fclose(f);
    if (!ok) throw std::runtime_error("SSTable write failed: " + path);
  }

 private:
  Options o_;
  std::string buf_, min_, max_;
  std::vector<std::pair<std::string, uint64_t>> index_;
  std::vector<uint64_t> hashes_;
  uint64_t count_ = 0;
};

class SSTable {
 public:
  uint64_t number = 0, file_size = 0, data_end = 0, count = 0;
  std::string path, min_key, max_key;

  static std::shared_ptr<SSTable> open(const std::string& path, uint64_t number) {
    auto t = std::make_shared<SSTable>();
    t->path = path; t->number = number;
    t->in_.open(path, std::ios::binary);
    if (!t->in_) throw std::runtime_error("cannot open " + path);
    t->in_.seekg(0, std::ios::end);
    t->file_size = (uint64_t)t->in_.tellg();
    if (t->file_size < kFooter) throw std::runtime_error("corrupt SSTable (too small): " + path);
    std::string f = t->read_range(t->file_size - kFooter, kFooter);
    if (get64(f.data() + 40) != kMagic) throw std::runtime_error("corrupt SSTable (bad magic): " + path);
    uint64_t io = get64(f.data()), is = get64(f.data() + 8), bo = get64(f.data() + 16), bs = get64(f.data() + 24);
    t->count = get64(f.data() + 32);
    t->data_end = io;
    std::string ib = t->read_range(io, is);
    const char* p = ib.data();
    uint32_t n = get32(p); p += 4;
    for (uint32_t i = 0; i < n; i++) {
      uint32_t kl = get32(p); p += 4;
      std::string k(p, kl); p += kl;
      uint64_t off = get64(p); p += 8;
      t->index.emplace_back(std::move(k), off);
    }
    uint32_t l = get32(p); p += 4; t->min_key.assign(p, l); p += l;
    l = get32(p); p += 4; t->max_key.assign(p, l);
    std::string bb = t->read_range(bo, bs);
    t->bloom.k = get32(bb.data());
    t->bloom.bits = bb.substr(4);
    return t;
  }

  std::string read_range(uint64_t off, uint64_t len) const {
    std::string s(len, '\0');
    in_.clear();
    in_.seekg((std::streamoff)off);
    in_.read(s.data(), (std::streamsize)len);
    if ((uint64_t)in_.gcount() != len) throw std::runtime_error("short read: " + path);
    return s;
  }

  // true if the key is present in this table (entry may be a tombstone)
  bool get(const std::string& key, Entry& out) const {
    if (key < min_key || key > max_key) return false;
    if (!bloom.may_contain(Bloom::hash(key))) return false;
    auto it = std::upper_bound(index.begin(), index.end(), key,
                               [](const std::string& k, const auto& p) { return k < p.first; });
    size_t i = (size_t)(it - index.begin()) - 1;
    uint64_t off = index[i].second;
    uint64_t end = (i + 1 < index.size()) ? index[i + 1].second : data_end;
    std::string blk = read_range(off, end - off);
    const char* p = blk.data();
    const char* e = p + blk.size();
    Entry cur;
    while (decode_entry(p, e, cur)) {
      if (cur.key == key) { out = std::move(cur); return true; }
      if (cur.key > key) break;
    }
    return false;
  }

  std::vector<std::pair<std::string, uint64_t>> index;
  Bloom bloom;

 private:
  mutable std::ifstream in_;
};

// Sequential iterator over one table's data region.
struct SSTIter {
  std::string data;
  const char* p;
  const char* end;
  Entry cur;
  bool valid = false;
  explicit SSTIter(const SSTable& t) : data(t.read_range(0, t.data_end)) {
    p = data.data(); end = p + data.size();
    next();
  }
  void next() { valid = decode_entry(p, end, cur); }
};

}  // namespace detail

// ================= DB =================
class DB {
 public:
  using Entry = detail::Entry;

  static std::unique_ptr<DB> Open(const std::string& dir, Options o = {}) {
    std::unique_ptr<DB> db(new DB(dir, o));
    db->recover();
    return db;
  }
  ~DB() = default;

  void Put(const std::string& k, const std::string& v) { write(k, v, false); }
  void Delete(const std::string& k) { write(k, "", true); }

  bool Get(const std::string& key, std::string* value) {
    std::lock_guard<std::mutex> g(mu_);
    Entry e;
    if (mem_.get(key, e)) return resolve(e, value);
    for (auto it = levels_[0].rbegin(); it != levels_[0].rend(); ++it)   // newest first
      if ((*it)->get(key, e)) return resolve(e, value);
    for (size_t l = 1; l < levels_.size(); l++) {
      auto& fs_ = levels_[l];
      auto it = std::lower_bound(fs_.begin(), fs_.end(), key,
                                 [](const std::shared_ptr<detail::SSTable>& f, const std::string& k) { return f->max_key < k; });
      if (it != fs_.end() && (*it)->get(key, e)) return resolve(e, value);
    }
    return false;
  }

  // Keys in [start, end) in order. Empty `end` means unbounded.
  std::vector<std::pair<std::string, std::string>> Scan(const std::string& start, const std::string& end,
                                                         size_t limit = SIZE_MAX) {
    std::lock_guard<std::mutex> g(mu_);
    std::map<std::string, Entry> m;
    auto apply = [&](detail::SSTable& t) {
      if (t.max_key < start || (!end.empty() && t.min_key >= end)) return;
      detail::SSTIter it(t);
      for (; it.valid; it.next()) {
        if (it.cur.key < start) continue;
        if (!end.empty() && it.cur.key >= end) break;
        m[it.cur.key] = it.cur;
      }
    };
    for (size_t l = levels_.size() - 1; l >= 1; l--) for (auto& f : levels_[l]) apply(*f);  // oldest data first
    for (auto& f : levels_[0]) apply(*f);
    for (auto& [k, v] : mem_.data()) {
      if (k < start || (!end.empty() && k >= end)) continue;
      m[k] = {k, v.first, v.second};
    }
    std::vector<std::pair<std::string, std::string>> out;
    for (auto& [k, e] : m) {
      if (e.deleted) continue;
      out.emplace_back(k, e.value);
      if (out.size() >= limit) break;
    }
    return out;
  }

  void Flush() { std::lock_guard<std::mutex> g(mu_); flush_locked(); }

  // Compacts until every level is within its limits; with `full`, pushes everything down.
  void CompactAll() {
    std::lock_guard<std::mutex> g(mu_);
    flush_locked();
    for (int l = 0; l < o_.max_levels - 1; l++)
      while (!levels_[l].empty() && (l == 0 || has_data_below(l))) { compact_level(l); if (l > 0) break; }
  }

  std::string Stats() {
    std::lock_guard<std::mutex> g(mu_);
    std::ostringstream s;
    s << "memtable: " << mem_.bytes() << " bytes\n";
    for (size_t l = 0; l < levels_.size(); l++)
      if (!levels_[l].empty()) s << "L" << l << ": " << levels_[l].size() << " files, " << level_bytes((int)l) << " bytes\n";
    return s.str();
  }

  size_t NumFiles(int level) { std::lock_guard<std::mutex> g(mu_); return levels_[level].size(); }

 private:
  using SSTPtr = std::shared_ptr<detail::SSTable>;

  DB(std::string dir, Options o) : dir_(std::move(dir)), o_(o) {}

  std::string path_of(uint64_t n, const char* ext) const {
    char buf[32]; std::snprintf(buf, sizeof buf, "%06llu.%s", (unsigned long long)n, ext);
    return (fs::path(dir_) / buf).string();
  }
  static bool resolve(const Entry& e, std::string* v) {
    if (e.deleted) return false;
    if (v) *v = e.value;
    return true;
  }

  void write(const std::string& k, const std::string& v, bool del) {
    std::lock_guard<std::mutex> g(mu_);
    wal_->append(k, v, del);       // 1. durable log first
    mem_.put(k, v, del);           // 2. then memtable
    if (mem_.bytes() >= o_.memtable_bytes) flush_locked();
  }

  // ---- recovery ----
  void recover() {
    fs::create_directories(dir_);
    levels_.resize(o_.max_levels);
    std::set<uint64_t> live;
    std::string mpath = (fs::path(dir_) / "MANIFEST").string();
    if (fs::exists(mpath)) {
      std::ifstream in(mpath);
      std::string tag;
      while (in >> tag) {
        if (tag == "next_file") in >> next_file_;
        else if (tag == "log") in >> log_number_;
        else if (tag == "sst") {
          int lvl; uint64_t num; in >> lvl >> num;
          levels_.at(lvl).push_back(detail::SSTable::open(path_of(num, "sst"), num));
          live.insert(num);
        }
      }
    }
    std::sort(levels_[0].begin(), levels_[0].end(), [](auto& a, auto& b) { return a->number < b->number; });
    for (size_t l = 1; l < levels_.size(); l++)
      std::sort(levels_[l].begin(), levels_[l].end(), [](auto& a, auto& b) { return a->min_key < b->min_key; });

    std::vector<uint64_t> wals;
    for (auto& de : fs::directory_iterator(dir_)) {
      std::string name = de.path().filename().string();
      std::string ext = de.path().extension().string();
      if (name == "MANIFEST.tmp") { detail::remove_quiet(de.path()); continue; }
      if (ext != ".sst" && ext != ".wal") continue;
      uint64_t num = std::stoull(name.substr(0, name.find('.')));
      next_file_ = std::max(next_file_, num + 1);
      if (ext == ".sst" && !live.count(num)) detail::remove_quiet(de.path());           // orphan from crashed flush/compaction
      else if (ext == ".wal") {
        if (num < log_number_) detail::remove_quiet(de.path());                         // already persisted in SSTables
        else wals.push_back(num);
      }
    }
    std::sort(wals.begin(), wals.end());
    for (uint64_t n : wals) {
      for (auto& e : detail::read_wal(path_of(n, "wal"))) mem_.put(e.key, e.value, e.deleted);
      stale_wals_.push_back(n);
    }
    flush_locked();   // persists recovered data, opens a fresh WAL, retires old ones
  }

  // ---- flush ----
  void flush_locked() {
    if (!mem_.empty()) {
      uint64_t num = next_file_++;
      detail::SSTWriter w(o_);
      for (auto& [k, v] : mem_.data()) w.add({k, v.first, v.second});
      w.finish(path_of(num, "sst"));
      levels_[0].push_back(detail::SSTable::open(path_of(num, "sst"), num));
    }
    uint64_t old_wal = wal_number_;
    uint64_t new_wal = next_file_++;
    wal_.reset();
    wal_ = std::make_unique<detail::WalWriter>(path_of(new_wal, "wal"), o_.sync_wal);
    wal_number_ = log_number_ = new_wal;
    write_manifest();                       // commit point
    if (old_wal) detail::remove_quiet(path_of(old_wal, "wal"));
    for (uint64_t n : stale_wals_) detail::remove_quiet(path_of(n, "wal"));
    stale_wals_.clear();
    mem_.clear();
    maybe_compact();
  }

  void write_manifest() {
    std::ostringstream s;
    s << "next_file " << next_file_ << "\nlog " << log_number_ << "\n";
    for (size_t l = 0; l < levels_.size(); l++)
      for (auto& f : levels_[l]) s << "sst " << l << " " << f->number << "\n";
    std::string tmp = (fs::path(dir_) / "MANIFEST.tmp").string();
    std::string fin = (fs::path(dir_) / "MANIFEST").string();
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) throw std::runtime_error("cannot write manifest");
    std::string d = s.str();
    std::fwrite(d.data(), 1, d.size(), f);
    detail::sync_file(f);
    std::fclose(f);
    fs::rename(tmp, fin);                   // atomic replace
  }

  // ---- compaction ----
  uint64_t level_bytes(int l) const {
    uint64_t b = 0;
    for (auto& f : levels_[l]) b += f->file_size;
    return b;
  }
  uint64_t level_limit(int l) const {
    uint64_t lim = o_.level_base_bytes;
    for (int i = 1; i < l; i++) lim *= o_.level_multiplier;
    return lim;
  }
  bool has_data_below(int l) const {
    for (int i = l + 1; i < (int)levels_.size(); i++) if (!levels_[i].empty()) return true;
    return false;
  }

  void maybe_compact() {
    for (;;) {
      if (levels_[0].size() >= o_.l0_compaction_trigger) { compact_level(0); continue; }
      bool did = false;
      for (int l = 1; l < o_.max_levels - 1; l++)
        if (level_bytes(l) > level_limit(l)) { compact_level(l); did = true; break; }
      if (!did) break;
    }
  }

  void compact_level(int L) {
    std::vector<SSTPtr> inputs, lower, ordered;
    if (L == 0) inputs = levels_[0]; else inputs = {levels_[L][0]};
    std::string lo = inputs[0]->min_key, hi = inputs[0]->max_key;
    for (auto& f : inputs) { lo = std::min(lo, f->min_key); hi = std::max(hi, f->max_key); }
    for (auto& f : levels_[L + 1]) if (!(f->max_key < lo || f->min_key > hi)) lower.push_back(f);

    // newest source first, so that on equal keys the lowest index wins
    if (L == 0) ordered.assign(inputs.rbegin(), inputs.rend()); else ordered = inputs;
    ordered.insert(ordered.end(), lower.begin(), lower.end());
    bool drop_tombstones = !has_data_below(L + 1);

    std::vector<std::unique_ptr<detail::SSTIter>> its;
    for (auto& f : ordered) its.push_back(std::make_unique<detail::SSTIter>(*f));

    std::vector<SSTPtr> outputs;
    std::unique_ptr<detail::SSTWriter> w;
    auto close_writer = [&] {
      if (!w || w->count() == 0) { w.reset(); return; }
      uint64_t num = next_file_++;
      w->finish(path_of(num, "sst"));
      outputs.push_back(detail::SSTable::open(path_of(num, "sst"), num));
      w.reset();
    };
    for (;;) {
      int best = -1;
      for (size_t i = 0; i < its.size(); i++)
        if (its[i]->valid && (best < 0 || its[i]->cur.key < its[best]->cur.key)) best = (int)i;
      if (best < 0) break;
      Entry e = its[best]->cur;
      for (auto& it : its) while (it->valid && it->cur.key == e.key) it->next();   // skip older versions
      if (e.deleted && drop_tombstones) continue;
      if (!w) w = std::make_unique<detail::SSTWriter>(o_);
      w->add(e);
      if (w->size() >= o_.target_file_bytes) close_writer();
    }
    close_writer();

    // install the new version atomically via the manifest
    auto in_set = [](const std::vector<SSTPtr>& v, const SSTPtr& f) {
      return std::any_of(v.begin(), v.end(), [&](const SSTPtr& x) { return x->number == f->number; });
    };
    auto erase_from = [&](std::vector<SSTPtr>& lvl, const std::vector<SSTPtr>& rm) {
      lvl.erase(std::remove_if(lvl.begin(), lvl.end(), [&](const SSTPtr& f) { return in_set(rm, f); }), lvl.end());
    };
    erase_from(levels_[L], inputs);
    erase_from(levels_[L + 1], lower);
    for (auto& f : outputs) levels_[L + 1].push_back(f);
    std::sort(levels_[L + 1].begin(), levels_[L + 1].end(), [](auto& a, auto& b) { return a->min_key < b->min_key; });
    write_manifest();

    std::vector<std::string> dead;
    for (auto& f : ordered) dead.push_back(f->path);
    its.clear(); ordered.clear(); inputs.clear(); lower.clear();
    for (auto& p : dead) detail::remove_quiet(p);
  }

  std::string dir_;
  Options o_;
  std::mutex mu_;
  detail::MemTable mem_;
  std::unique_ptr<detail::WalWriter> wal_;
  std::vector<std::vector<SSTPtr>> levels_;   // L0: oldest->newest, may overlap; L1+: sorted, disjoint
  std::vector<uint64_t> stale_wals_;
  uint64_t next_file_ = 1, log_number_ = 0, wal_number_ = 0;
};

}  // namespace lsm
