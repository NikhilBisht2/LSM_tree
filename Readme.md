<div align="center">

#  LSM-Tree Storage Engine

**A crash-safe, LevelDB-style key-value store built from scratch in modern C++17**

[![Tests](https://github.com/NikhilBisht2/LSM_tree/actions/workflows/ci.yml/badge.svg)](https://github.com/NikhilBisht2/LSM_tree/actions/workflows/ci.yml)
![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)
![Header-only](https://img.shields.io/badge/header--only-yes-success.svg)
![Platforms](https://img.shields.io/badge/Linux%20%7C%20macOS%20%7C%20Windows-supported-lightgrey.svg)

WAL · MemTable · SSTables · Bloom Filters · Leveled Compaction · Crash Recovery

</div>

---

##  Highlights

| | |
|---|---|
|  **Durable** | Every write hits a CRC-protected write-ahead log before the memtable; optional `fsync` per write |
|  **Fast reads** | Bloom filters + sparse index mean a point lookup touches at most one data block per file |
|  **Self-maintaining** | Leveled compaction merges overlapping data and drops tombstones at the bottom level |
|  **Crash-safe** | Atomic `MANIFEST` commit point, orphan cleanup and torn-tail WAL replay on open |
|  **Zero dependencies** | One header (`lsm.hpp`), a REPL, tests and a benchmark harness |
|  **Verified** | CI on g++, clang++, macOS, Windows, plus an ASan + UBSan job |

---

##  Quick Start

```bash
# Run the test suite
g++ -std=c++17 -O2 -o lsm_test test.cpp && ./lsm_test

# Try the interactive REPL
g++ -std=c++17 -O2 -o lsm_cli main.cpp && ./lsm_cli ./data

# Or with CMake
cmake -B build && cmake --build build && ctest --test-dir build
```

### API

```cpp
auto db = lsm::DB::Open("./data", opts);

db->Put(k, v);
db->Delete(k);
db->Get(k, &v);
db->Scan(start, end);
db->Flush();
db->CompactAll();
db->Stats();
```

---

##  Architecture

```mermaid
flowchart TB
    Client(["Client: Put / Get / Delete / Scan"])

    subgraph Memory["In memory"]
        MT["MemTable<br/>ordered std::map<br/>deletes = tombstones"]
    end

    subgraph Disk["On disk"]
        WAL[("WAL<br/>crc32 | len | entry")]
        MAN[("MANIFEST<br/>live SSTables + oldest live WAL")]
        subgraph LSM["Leveled SSTables"]
            L0["L0 (files may overlap)"]
            L1["L1 (disjoint)"]
            L2["L2 ... Ln (disjoint)"]
        end
    end

    Client -->|"1. append"| WAL
    Client -->|"2. insert"| MT
    MT -->|"flush at memtable_bytes"| L0
    L0 -->|"compaction"| L1
    L1 -->|"compaction"| L2
    L0 -.->|"commit"| MAN
    L1 -.->|"commit"| MAN
    L2 -.->|"commit"| MAN
    Client -.->|"reads"| MT
    Client -.->|"reads"| LSM
```

---

##  Workflows

###  Write path

Durability first: the log is written *before* the memtable is touched.

```mermaid
sequenceDiagram
    participant C as Client
    participant D as DB (global mutex)
    participant W as WAL
    participant M as MemTable
    participant S as SSTable (L0)
    participant F as MANIFEST

    C->>D: Put(k, v)
    D->>W: append [crc32][len][entry]
    opt Options::sync_wal
        W->>W: fsync
    end
    D->>M: insert (k, v)
    alt memtable >= memtable_bytes
        D->>S: flush sorted entries to new SSTable
        D->>F: atomically update MANIFEST
        D->>W: start fresh WAL
    end
    D-->>C: OK
```

###  Read path

Newest data wins, so lookups check the freshest sources first and stop at the first hit.

```mermaid
flowchart TD
    A(["Get(key)"]) --> B{"In MemTable?"}
    B -->|"value"| R1(["Return value"])
    B -->|"tombstone"| R2(["Return not found"])
    B -->|"miss"| C["Search L0 files, newest first"]
    C --> D["Search L1 ... Ln, one candidate file per level"]
    D --> E{"For each SSTable"}
    E --> F{"Key inside file's<br/>min/max range?"}
    F -->|"no"| E
    F -->|"yes"| G{"Bloom filter<br/>says maybe?"}
    G -->|"no (skip disk)"| E
    G -->|"yes"| H["Binary search sparse index"]
    H --> I["Scan one block"]
    I -->|"found"| R1
    I -->|"not found"| E
    E -->|"all exhausted"| R2
```

###  Compaction (leveled)

```mermaid
flowchart LR
    subgraph T1["Trigger 1: L0 reaches l0_compaction_trigger files"]
        direction LR
        a0["L0 files<br/>(overlapping)"] --> m1{{"Merge"}}
        a1["Overlapping L1 files"] --> m1
        m1 --> o1["New L1 files"]
    end

    subgraph T2["Trigger 2: Ln over base x multiplier^(n-1)"]
        direction LR
        b0["Pick one Ln file"] --> m2{{"Merge"}}
        b1["Overlapping Ln+1 files"] --> m2
        m2 --> o2["New Ln+1 files"]
    end
```

Merge rules:

- **Newest version wins** when the same key appears in several inputs.
- **Tombstones are dropped only at the bottom-most level**, where nothing older can resurface.
- New files are committed via the `MANIFEST`, then the inputs are deleted.

###  Crash recovery

```mermaid
flowchart TD
    S(["DB::Open(dir)"]) --> A["Load MANIFEST<br/>(live SSTables + oldest live WAL)"]
    A --> B["Delete orphan SSTables<br/>(left by crashed flush or compaction)"]
    B --> C["Replay WALs >= logged WAL number"]
    C --> D{"Torn or corrupt<br/>record (bad CRC)?"}
    D -->|"yes"| E["Stop replay at the bad tail"]
    D -->|"no"| F["Apply entry to MemTable"]
    F --> C
    E --> G["Flush recovered MemTable"]
    C -->|"end of log"| G
    G --> H["Start a fresh WAL"]
    H --> Z(["Ready for reads and writes"])
```

> **Why the MANIFEST is the commit point:** it is written to a temp file, `fsync`ed, then atomically renamed. At any instant the database is either in the old state or the new one, never half-way.

---

##  On-Disk Formats

### SSTable

```text
┌──────────────────────────────────────────┐
│  Data entries (sorted by key)            │
├──────────────────────────────────────────┤
│  Sparse index (one key per block)        │
├──────────────────────────────────────────┤
│  Bloom filter                            │
├──────────────────────────────────────────┤
│  Footer: 48 bytes + magic number         │
└──────────────────────────────────────────┘
```

Point read cost: **range check → bloom filter → binary search sparse index → scan one block.**

### WAL record

```text
┌──────────┬──────────┬───────────────────┐
│  crc32   │   len    │       entry       │
└──────────┴──────────┴───────────────────┘
```

---

##  Benchmarks

```bash
g++ -std=c++17 -O2 -o lsm_bench bench.cpp && ./lsm_bench --num=200000 --value_size=100
```

**Flags:** `--num`, `--value_size`, `--sync_num` (ops for the fsync-per-write test), `--dir`

**Workloads:** `fillseq`, `fillrandom`, `overwrite`, `readrandom` (p50/p99/max latency), `readmissing` (bloom-filter path), `scan(all)`, `deleterandom`, `compact_all`, `reopen`, `fillsync`

Sample run: 200k ops, 100 B values, shared cloud sandbox, page-cache warm. *Treat as relative, not absolute.*

| Workload | Throughput (ops/s) | Notes |
|---|---:|---|
| `fillseq` | ~565k | |
| `fillrandom` | ~498k | |
| `overwrite` | ~290k | |
| `readrandom` | ~564k | p50 1.8 µs, p99 3.1 µs |
| `readmissing` | ~5.6M | Bloom filters skip disk reads |
| `fillsync` | ~11.7k | `fsync` on every write |

CI runs a smaller smoke benchmark and uploads the output as an artifact.

---

##  Testing & CI

`.github/workflows/ci.yml` builds and runs the suite with CMake/CTest on:

- **Linux** (g++ and clang++)
- **macOS**
- **Windows** (best-effort)
- A separate **AddressSanitizer + UBSan** job

---

##  Limitations (deliberate simplifications)

- Single global mutex
- Synchronous flush and compaction
- No block cache or compression
- No snapshots or iterators (`Scan` materializes the range)
- No directory lock
- Little-endian hosts only

---

##  Possible Next Steps

- Background compaction thread
- Block cache and compression
- Snapshots and lazy iterators
- Directory lock for multi-process safety

---
