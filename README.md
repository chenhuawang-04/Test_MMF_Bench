# Test_MMF_Bench

A reproducible benchmark for **memory-mapped files (MMF)** on **Windows / C++23 / clang**.

It compares three data access strategies:

- `mmap`: `CreateFileMapping + MapViewOfFile`
- `preload`: load the whole file into heap memory (`std::vector<uint8_t>`)
- `positioned`: positioned file I/O (`SetFilePointerEx + ReadFile`)

The benchmark covers multiple access patterns, cold/warm cache states, multi-thread random access, and memory/page-fault telemetry.

---

## 1) Build

```powershell
clang++ -std=c++23 -O3 -DNDEBUG mmf_bench.cpp -o mmf_bench.exe -lpsapi
```

---

## 2) Quick run

```powershell
./mmf_bench.exe --sizes-mib=64,512 --repeats=3 --max-scan-mib=256 --evict-mib=1024 --max-random-ops=500000 --threads=8 --csv=pilot.csv
```

---

## 3) What gets measured

For each test case:

- setup time (`setup_ms`)
- timed execution latency (`run_ms`)
- throughput (`throughput_mib_s`)
- per-op latency (`ns_per_op`)
- page faults (setup/timed/total)
- process memory deltas:
  - working set
  - private usage

CSV output is produced for further analysis and plotting.

---

## 4) Current pilot results (from this machine)

Command used:

```powershell
./mmf_bench.exe --sizes-mib=64,512 --repeats=3 --max-scan-mib=256 --evict-mib=1024 --max-random-ops=500000 --threads=8 --csv=pilot.csv
```

### 4.1 Random-read performance (median, MiB/s)

| size | pattern | cache | preload | mmap | positioned |
|---:|---|---|---:|---:|---:|
| 64 | rand_64_read | warm | 211.57 | 194.10 | 12.55 |
| 64 | rand_4k_read | warm | 9540.70 | 4239.79 | 842.09 |
| 64 | rand_4k_read_mt (8 threads) | warm | 31219.51 | 11735.37 | 1191.54 |
| 512 | rand_64_read | warm | 229.90 | 175.08 | 11.67 |
| 512 | rand_4k_read | warm | 10712.37 | 3723.01 | 725.12 |
| 512 | rand_4k_read_mt (8 threads) | warm | 43857.39 | 14534.64 | 1167.65 |

### 4.2 Memory and page-fault behavior (representative)

`seq_read + cold`, setup-stage medians:

| size | mode | setup_ws_kib | setup_private_kib | setup_pagefault |
|---:|---|---:|---:|---:|
| 64 | mmap | 0 | 128 | 0 |
| 64 | preload | 65540 | 65664 | 16416 |
| 64 | positioned | 0 | 0 | 0 |
| 512 | mmap | 0 | 1028 | 0 |
| 512 | preload | 524292 | 525320 | 131330 |
| 512 | positioned | 0 | 0 | 0 |

### 4.3 Concise takeaways

- **Random-read speed** in this pilot: `preload > mmap >> positioned`.
- **Memory footprint**: `preload` costs much more private memory than `mmap`.
- **Cold vs warm**: `mmap` shifts many page faults into the timed phase under cold cache, then drops sharply in warm runs.
- **Practical trade-off**:
  - choose `preload` for max random-read speed when memory is abundant;
  - choose `mmap` for a better speed/memory balance;
  - avoid `positioned` for small random reads.

---

## 5) Access patterns included

- `seq_read`
- `stride_4k_read`
- `rand_64_read`
- `rand_4k_read`
- `rand_4k_read_mt`
- `seq_write_4k`

---

## 6) Notes

- This implementation currently targets Windows (Win32 mapping APIs).
- Cold-cache mode is approximated by scanning a large eviction file before each cold run.
- Write tests operate on temporary copied files to avoid mutating the base dataset.

