# LSM-Tree Storage Engine (C++17)

Header-only engine (`lsm.hpp`), a REPL (`main.cpp`) and tests (`test.cpp`).

    g++ -std=c++17 -O2 -o lsm_test test.cpp && ./lsm_test
    g++ -std=c++17 -O2 -o lsm_cli main.cpp && ./lsm_cli ./data
    # or: cmake -B build && cmake --build build && ctest --test-dir build

## API
    auto db = lsm::DB::Open("./data", opts);
    db->Put(k, v); db->Delete(k); db->Get(k, &v);
    db->Scan(start, end);  db->Flush();  db->CompactAll();  db->Stats();

## Design
- **WAL**: every write is appended as `[crc32][len][entry]` before touching the memtable. `Options::sync_wal` adds fsync per write.
- **MemTable**: ordered `std::map`; deletes are tombstones. Flushed at `memtable_bytes`.
- **SSTable**: `[entries][sparse index][bloom filter][48-byte footer + magic]`. Point reads: range check -> bloom -> binary search the sparse index -> scan one block.
- **Compaction (leveled)**: L0 files may overlap; at `l0_compaction_trigger` files, L0 merges with overlapping L1 files. Ln (n>=1) is disjoint and compacts one file down when over `base * multiplier^(n-1)`. Newest version wins; tombstones are dropped at the bottom-most level.
- **Crash recovery**: `MANIFEST` (written to a temp file, fsynced, atomically renamed) is the commit point listing live SSTables and the oldest live WAL. On open: load manifest, delete orphan SSTs (crashed flush/compaction), replay WALs >= the logged number (stopping at a torn/corrupt tail), flush, start a fresh WAL.

## Limits (deliberate simplifications)
Single global mutex, synchronous flush/compaction, no block cache or compression, no snapshots/iterators (Scan materializes the range), no directory lock, little-endian hosts only.

## CI
`.github/workflows/ci.yml` builds and runs the tests with CMake/CTest on Linux (g++, clang++), macOS and Windows (best-effort), plus a separate job running the suite under AddressSanitizer + UBSan.
