#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#else
#error "This benchmark currently targets Windows (CreateFileMapping/MapViewOfFile)."
#endif

using Clock = std::chrono::steady_clock;

namespace {

std::atomic<std::uint64_t> g_sink{0};

struct MemSnapshot {
    std::uint64_t working_set = 0;      // bytes
    std::uint64_t peak_working_set = 0; // bytes
    std::uint64_t private_usage = 0;    // bytes
    std::uint64_t pagefile_usage = 0;   // bytes
    std::uint64_t page_faults = 0;      // count
};

MemSnapshot take_mem_snapshot() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return {};
    }
    MemSnapshot s;
    s.working_set = static_cast<std::uint64_t>(pmc.WorkingSetSize);
    s.peak_working_set = static_cast<std::uint64_t>(pmc.PeakWorkingSetSize);
    s.private_usage = static_cast<std::uint64_t>(pmc.PrivateUsage);
    s.pagefile_usage = static_cast<std::uint64_t>(pmc.PagefileUsage);
    s.page_faults = static_cast<std::uint64_t>(pmc.PageFaultCount);
    return s;
}

std::int64_t diff_u64(std::uint64_t a, std::uint64_t b) {
    return static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
}

enum class Mode {
    MMap,
    Preload,
    Positioned
};

enum class Pattern {
    SeqRead,
    Stride4KRead,
    Rand64Read,
    Rand4KRead,
    Rand4KReadMT,
    SeqWrite4K
};

enum class CacheState {
    Cold,
    Warm
};

std::string to_string(Mode m) {
    switch (m) {
    case Mode::MMap: return "mmap";
    case Mode::Preload: return "preload";
    case Mode::Positioned: return "positioned";
    }
    return "unknown";
}

std::string to_string(Pattern p) {
    switch (p) {
    case Pattern::SeqRead: return "seq_read";
    case Pattern::Stride4KRead: return "stride_4k_read";
    case Pattern::Rand64Read: return "rand_64_read";
    case Pattern::Rand4KRead: return "rand_4k_read";
    case Pattern::Rand4KReadMT: return "rand_4k_read_mt";
    case Pattern::SeqWrite4K: return "seq_write_4k";
    }
    return "unknown";
}

std::string to_string(CacheState s) {
    return s == CacheState::Cold ? "cold" : "warm";
}

bool is_write_pattern(Pattern p) {
    return p == Pattern::SeqWrite4K;
}

bool is_mt_pattern(Pattern p) {
    return p == Pattern::Rand4KReadMT;
}

struct SplitMix64 {
    std::uint64_t x;
    explicit SplitMix64(std::uint64_t seed) : x(seed) {}
    std::uint64_t next() {
        std::uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31U);
    }
    std::uint64_t next_bounded(std::uint64_t n) {
        return n == 0 ? 0 : next() % n;
    }
};

std::uint64_t hash_mix(std::uint64_t acc, std::uint8_t v) {
    acc ^= static_cast<std::uint64_t>(v) + 0x9e3779b97f4a7c15ULL + (acc << 6U) + (acc >> 2U);
    return acc;
}

std::vector<std::string> split_csv(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::optional<Mode> parse_mode(std::string_view s) {
    if (s == "mmap") return Mode::MMap;
    if (s == "preload") return Mode::Preload;
    if (s == "positioned") return Mode::Positioned;
    return std::nullopt;
}

std::optional<Pattern> parse_pattern(std::string_view s) {
    if (s == "seq_read") return Pattern::SeqRead;
    if (s == "stride_4k_read") return Pattern::Stride4KRead;
    if (s == "rand_64_read") return Pattern::Rand64Read;
    if (s == "rand_4k_read") return Pattern::Rand4KRead;
    if (s == "rand_4k_read_mt") return Pattern::Rand4KReadMT;
    if (s == "seq_write_4k") return Pattern::SeqWrite4K;
    return std::nullopt;
}

std::uint64_t parse_u64_or_die(std::string_view s, std::string_view key) {
    try {
        return static_cast<std::uint64_t>(std::stoull(std::string(s)));
    } catch (...) {
        std::cerr << "Invalid numeric value for " << key << ": " << s << "\n";
        std::exit(2);
    }
}

struct Options {
    std::filesystem::path work_dir = ".";
    std::string file_prefix = "dataset";
    std::vector<std::size_t> sizes_mib{128, 512, 2048};
    std::vector<Mode> modes{Mode::MMap, Mode::Preload, Mode::Positioned};
    std::vector<Pattern> patterns{
        Pattern::SeqRead,
        Pattern::Stride4KRead,
        Pattern::Rand64Read,
        Pattern::Rand4KRead,
        Pattern::Rand4KReadMT,
        Pattern::SeqWrite4K
    };
    int repeats = 5;
    bool run_cold = true;
    bool run_warm = true;
    std::size_t evict_mib = 2048;
    std::size_t max_scan_mib = 1024;
    std::size_t max_random_ops = 4'000'000;
    int threads = std::max(2u, std::thread::hardware_concurrency() / 2);
    bool force_regen = false;
    bool keep_write_copies = false;
    bool flush_mmap_on_write = true;
    std::uint64_t seed = 0x20260421ULL;
    std::filesystem::path csv_path = "mmf_bench_results.csv";
};

void print_help(const char* exe) {
    std::cout
        << "Usage: " << exe << " [options]\n\n"
        << "Options:\n"
        << "  --work-dir=PATH              Working directory for data/csv (default: .)\n"
        << "  --file-prefix=NAME           Data file prefix (default: dataset)\n"
        << "  --sizes-mib=A,B,C            File sizes in MiB (default: 128,512,2048)\n"
        << "  --modes=mmap,preload,...     Modes: mmap, preload, positioned\n"
        << "  --patterns=...               Patterns: seq_read,stride_4k_read,rand_64_read,\n"
        << "                               rand_4k_read,rand_4k_read_mt,seq_write_4k\n"
        << "  --repeats=N                  Repeats per case (default: 5)\n"
        << "  --cache=cold,warm            Cache states to run (default: cold,warm)\n"
        << "  --evict-mib=N                Eviction file size in MiB for cold runs (default: 2048)\n"
        << "  --max-scan-mib=N             Max bytes touched per run in MiB (default: 1024)\n"
        << "  --max-random-ops=N           Max random operations per run (default: 4000000)\n"
        << "  --threads=N                  Threads for rand_4k_read_mt (default: hw/2)\n"
        << "  --seed=N                     RNG seed (default: 0x20260421)\n"
        << "  --csv=PATH                   CSV output path (default: mmf_bench_results.csv)\n"
        << "  --force-regen                Recreate dataset files even if existing\n"
        << "  --keep-write-copies          Keep temp files used by write cases\n"
        << "  --no-flush-mmap-write        Do not FlushViewOfFile in seq_write_4k\n"
        << "  --help                       Show this help\n\n"
        << "Example:\n"
        << "  mmf_bench.exe --sizes-mib=64,512,2048 --repeats=7 --threads=8\n";
}

Options parse_options(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_help(argv[0]);
            std::exit(0);
        }
        auto eq = arg.find('=');
        std::string key = arg;
        std::string val;
        if (eq != std::string::npos) {
            key = arg.substr(0, eq);
            val = arg.substr(eq + 1);
        }

        if (key == "--force-regen") {
            o.force_regen = true;
            continue;
        }
        if (key == "--keep-write-copies") {
            o.keep_write_copies = true;
            continue;
        }
        if (key == "--no-flush-mmap-write") {
            o.flush_mmap_on_write = false;
            continue;
        }

        if (eq == std::string::npos) {
            std::cerr << "Expected --key=value, got: " << arg << "\n";
            std::exit(2);
        }

        if (key == "--work-dir") {
            o.work_dir = val;
        } else if (key == "--file-prefix") {
            o.file_prefix = val;
        } else if (key == "--sizes-mib") {
            o.sizes_mib.clear();
            for (const auto& t : split_csv(val)) {
                auto n = parse_u64_or_die(t, key);
                if (n == 0) continue;
                o.sizes_mib.push_back(static_cast<std::size_t>(n));
            }
            if (o.sizes_mib.empty()) {
                std::cerr << "--sizes-mib cannot be empty.\n";
                std::exit(2);
            }
        } else if (key == "--modes") {
            o.modes.clear();
            for (const auto& t : split_csv(val)) {
                auto m = parse_mode(t);
                if (!m) {
                    std::cerr << "Unknown mode: " << t << "\n";
                    std::exit(2);
                }
                o.modes.push_back(*m);
            }
            if (o.modes.empty()) {
                std::cerr << "--modes cannot be empty.\n";
                std::exit(2);
            }
        } else if (key == "--patterns") {
            o.patterns.clear();
            for (const auto& t : split_csv(val)) {
                auto p = parse_pattern(t);
                if (!p) {
                    std::cerr << "Unknown pattern: " << t << "\n";
                    std::exit(2);
                }
                o.patterns.push_back(*p);
            }
            if (o.patterns.empty()) {
                std::cerr << "--patterns cannot be empty.\n";
                std::exit(2);
            }
        } else if (key == "--repeats") {
            o.repeats = static_cast<int>(parse_u64_or_die(val, key));
            if (o.repeats <= 0) o.repeats = 1;
        } else if (key == "--cache") {
            o.run_cold = false;
            o.run_warm = false;
            for (const auto& t : split_csv(val)) {
                if (t == "cold") o.run_cold = true;
                else if (t == "warm") o.run_warm = true;
                else {
                    std::cerr << "Unknown cache state: " << t << "\n";
                    std::exit(2);
                }
            }
            if (!o.run_cold && !o.run_warm) {
                std::cerr << "--cache cannot be empty.\n";
                std::exit(2);
            }
        } else if (key == "--evict-mib") {
            o.evict_mib = static_cast<std::size_t>(parse_u64_or_die(val, key));
        } else if (key == "--max-scan-mib") {
            o.max_scan_mib = static_cast<std::size_t>(parse_u64_or_die(val, key));
        } else if (key == "--max-random-ops") {
            o.max_random_ops = static_cast<std::size_t>(parse_u64_or_die(val, key));
        } else if (key == "--threads") {
            o.threads = static_cast<int>(parse_u64_or_die(val, key));
            if (o.threads < 1) o.threads = 1;
        } else if (key == "--seed") {
            o.seed = parse_u64_or_die(val, key);
        } else if (key == "--csv") {
            o.csv_path = val;
        } else {
            std::cerr << "Unknown option: " << key << "\n";
            std::exit(2);
        }
    }
    return o;
}

std::uint64_t mib_to_bytes(std::size_t mib) {
    return static_cast<std::uint64_t>(mib) * 1024ULL * 1024ULL;
}

std::filesystem::path dataset_path_for(const Options& o, std::size_t mib) {
    std::ostringstream oss;
    oss << o.file_prefix << "_" << mib << "MiB.bin";
    return o.work_dir / oss.str();
}

std::filesystem::path eviction_path_for(const Options& o) {
    std::ostringstream oss;
    oss << o.file_prefix << "_evict_" << o.evict_mib << "MiB.bin";
    return o.work_dir / oss.str();
}

bool ensure_random_file(const std::filesystem::path& path, std::uint64_t size_bytes, std::uint64_t seed, bool force_regen) {
    std::error_code ec;
    if (!force_regen && std::filesystem::exists(path, ec)) {
        auto sz = std::filesystem::file_size(path, ec);
        if (!ec && sz == size_bytes) return true;
    }

    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "Failed to create file: " << path << "\n";
        return false;
    }

    constexpr std::size_t kChunk = 8 * 1024 * 1024;
    std::vector<std::uint8_t> buf(kChunk);
    SplitMix64 rng(seed);

    std::uint64_t remain = size_bytes;
    while (remain > 0) {
        std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(remain, kChunk));
        for (std::size_t i = 0; i < n; ++i) {
            if ((i & 7U) == 0) {
                auto r = rng.next();
                for (int j = 0; j < 8 && i + static_cast<std::size_t>(j) < n; ++j) {
                    buf[i + static_cast<std::size_t>(j)] = static_cast<std::uint8_t>((r >> (8U * j)) & 0xffU);
                }
            }
        }
        out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(n));
        if (!out) {
            std::cerr << "Write failed for file: " << path << "\n";
            return false;
        }
        remain -= n;
    }

    out.flush();
    return static_cast<bool>(out);
}

class MMapRegion {
public:
    ~MMapRegion() { close(); }
    MMapRegion() = default;
    MMapRegion(const MMapRegion&) = delete;
    MMapRegion& operator=(const MMapRegion&) = delete;
    MMapRegion(MMapRegion&& rhs) noexcept { *this = std::move(rhs); }
    MMapRegion& operator=(MMapRegion&& rhs) noexcept {
        if (this == &rhs) return *this;
        close();
        file_ = rhs.file_;
        mapping_ = rhs.mapping_;
        view_ = rhs.view_;
        size_ = rhs.size_;
        writable_ = rhs.writable_;
        rhs.file_ = INVALID_HANDLE_VALUE;
        rhs.mapping_ = nullptr;
        rhs.view_ = nullptr;
        rhs.size_ = 0;
        rhs.writable_ = false;
        return *this;
    }

    bool open(const std::filesystem::path& path, bool writable) {
        close();
        writable_ = writable;
        DWORD access = writable ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        DWORD flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS;
        file_ = CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            std::cerr << "CreateFileW failed for mmap: " << path << " (err=" << GetLastError() << ")\n";
            return false;
        }

        LARGE_INTEGER li{};
        if (!GetFileSizeEx(file_, &li) || li.QuadPart <= 0) {
            std::cerr << "GetFileSizeEx failed for mmap.\n";
            close();
            return false;
        }
        size_ = static_cast<std::uint64_t>(li.QuadPart);

        DWORD prot = writable ? PAGE_READWRITE : PAGE_READONLY;
        mapping_ = CreateFileMappingW(file_, nullptr, prot, 0, 0, nullptr);
        if (!mapping_) {
            std::cerr << "CreateFileMappingW failed (err=" << GetLastError() << ")\n";
            close();
            return false;
        }

        DWORD mv_access = writable ? FILE_MAP_WRITE : FILE_MAP_READ;
        view_ = static_cast<std::uint8_t*>(MapViewOfFile(mapping_, mv_access, 0, 0, 0));
        if (!view_) {
            std::cerr << "MapViewOfFile failed (err=" << GetLastError() << ")\n";
            close();
            return false;
        }
        return true;
    }

    void close() {
        if (view_) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
        size_ = 0;
        writable_ = false;
    }

    [[nodiscard]] std::uint8_t* data() const { return view_; }
    [[nodiscard]] std::uint64_t size() const { return size_; }
    [[nodiscard]] bool writable() const { return writable_; }

    bool flush(std::uint64_t bytes) {
        if (!view_) return false;
        const SIZE_T n = bytes == 0 ? 0 : static_cast<SIZE_T>(bytes);
        return FlushViewOfFile(view_, n) != 0;
    }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    std::uint8_t* view_ = nullptr;
    std::uint64_t size_ = 0;
    bool writable_ = false;
};

class PositionedFile {
public:
    ~PositionedFile() { close(); }
    PositionedFile() = default;
    PositionedFile(const PositionedFile&) = delete;
    PositionedFile& operator=(const PositionedFile&) = delete;
    PositionedFile(PositionedFile&& rhs) noexcept { *this = std::move(rhs); }
    PositionedFile& operator=(PositionedFile&& rhs) noexcept {
        if (this == &rhs) return *this;
        close();
        h_ = rhs.h_;
        size_ = rhs.size_;
        writable_ = rhs.writable_;
        rhs.h_ = INVALID_HANDLE_VALUE;
        rhs.size_ = 0;
        rhs.writable_ = false;
        return *this;
    }

    bool open(const std::filesystem::path& path, bool writable, bool random_hint) {
        close();
        writable_ = writable;
        DWORD access = writable ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        DWORD flags = FILE_ATTRIBUTE_NORMAL | (random_hint ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN);
        h_ = CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) {
            std::cerr << "CreateFileW failed for positioned file: " << path << " (err=" << GetLastError() << ")\n";
            return false;
        }
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(h_, &li) || li.QuadPart <= 0) {
            std::cerr << "GetFileSizeEx failed for positioned file.\n";
            close();
            return false;
        }
        size_ = static_cast<std::uint64_t>(li.QuadPart);
        return true;
    }

    bool read_at(std::uint64_t offset, void* dst, DWORD len) const {
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(h_, li, nullptr, FILE_BEGIN)) return false;
        DWORD got = 0;
        if (!ReadFile(h_, dst, len, &got, nullptr)) return false;
        return got == len;
    }

    bool write_at(std::uint64_t offset, const void* src, DWORD len) const {
        LARGE_INTEGER li{};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(h_, li, nullptr, FILE_BEGIN)) return false;
        DWORD wrote = 0;
        if (!WriteFile(h_, src, len, &wrote, nullptr)) return false;
        return wrote == len;
    }

    bool reset_pointer_to_begin() const {
        LARGE_INTEGER li{};
        li.QuadPart = 0;
        return SetFilePointerEx(h_, li, nullptr, FILE_BEGIN) != 0;
    }

    bool read_next(void* dst, DWORD len, DWORD& got) const {
        got = 0;
        return ReadFile(h_, dst, len, &got, nullptr) != 0;
    }

    bool flush() const {
        return FlushFileBuffers(h_) != 0;
    }

    [[nodiscard]] std::uint64_t size() const { return size_; }
    [[nodiscard]] bool writable() const { return writable_; }
    [[nodiscard]] bool valid() const { return h_ != INVALID_HANDLE_VALUE; }

    void close() {
        if (h_ != INVALID_HANDLE_VALUE) {
            CloseHandle(h_);
            h_ = INVALID_HANDLE_VALUE;
        }
        size_ = 0;
        writable_ = false;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::uint64_t size_ = 0;
    bool writable_ = false;
};

std::optional<std::vector<std::uint8_t>> preload_file(const std::filesystem::path& path) {
    std::error_code ec;
    auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0) {
        std::cerr << "file_size failed for preload: " << path << "\n";
        return std::nullopt;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::cerr << "Failed to open for preload: " << path << "\n";
        return std::nullopt;
    }
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    if (!in || static_cast<std::size_t>(in.gcount()) != buf.size()) {
        std::cerr << "Failed to read full file for preload.\n";
        return std::nullopt;
    }
    return buf;
}

std::uint64_t run_seq_read_ptr(const std::uint8_t* data, std::size_t span) {
    std::uint64_t acc = 0x123456789abcdef0ULL;
    for (std::size_t i = 0; i < span; ++i) acc = hash_mix(acc, data[i]);
    return acc;
}

std::uint64_t run_stride_4k_ptr(const std::uint8_t* data, std::size_t span) {
    std::uint64_t acc = 0xfeedfacecafebeefULL;
    constexpr std::size_t kStride = 4096;
    for (std::size_t i = 0; i < span; i += kStride) acc = hash_mix(acc, data[i]);
    return acc;
}

std::uint64_t run_rand_block_ptr(const std::uint8_t* data, std::size_t span, std::size_t block, std::size_t sample_step,
                                 std::size_t ops, std::uint64_t seed, std::size_t align) {
    if (span < block || block == 0) return 0;
    std::uint64_t acc = 0x9f4a7c15d3cafe01ULL;
    const std::size_t max_off = span - block;
    const std::size_t buckets = (max_off / align) + 1;
    SplitMix64 rng(seed);
    for (std::size_t i = 0; i < ops; ++i) {
        std::size_t off = static_cast<std::size_t>(rng.next_bounded(buckets)) * align;
        for (std::size_t j = 0; j < block; j += sample_step) {
            acc = hash_mix(acc, data[off + j]);
        }
    }
    return acc;
}

std::uint64_t run_seq_write_4k_ptr(std::uint8_t* data, std::size_t span) {
    std::uint64_t acc = 0x4242424242424242ULL;
    constexpr std::size_t kStride = 4096;
    for (std::size_t i = 0; i < span; i += kStride) {
        data[i] ^= 0x5aU;
        acc = hash_mix(acc, data[i]);
    }
    return acc;
}

std::uint64_t run_seq_read_positioned(PositionedFile& pf, std::size_t span, std::size_t chunk_bytes) {
    if (!pf.reset_pointer_to_begin()) return 0;
    std::vector<std::uint8_t> buf(chunk_bytes);
    std::uint64_t acc = 0x123456789abcdef0ULL;
    std::size_t remain = span;
    while (remain > 0) {
        const DWORD ask = static_cast<DWORD>(std::min<std::size_t>(remain, buf.size()));
        DWORD got = 0;
        if (!pf.read_next(buf.data(), ask, got)) return 0;
        if (got == 0) break;
        for (DWORD i = 0; i < got; ++i) acc = hash_mix(acc, buf[i]);
        remain -= got;
    }
    return acc;
}

std::uint64_t run_stride_4k_positioned(PositionedFile& pf, std::size_t span) {
    std::uint64_t acc = 0xfeedfacecafebeefULL;
    constexpr std::size_t kStride = 4096;
    std::uint8_t b = 0;
    for (std::size_t off = 0; off < span; off += kStride) {
        if (!pf.read_at(off, &b, 1)) return 0;
        acc = hash_mix(acc, b);
    }
    return acc;
}

std::uint64_t run_rand_block_positioned(PositionedFile& pf, std::size_t span, std::size_t block, std::size_t sample_step,
                                        std::size_t ops, std::uint64_t seed, std::size_t align) {
    if (span < block || block == 0) return 0;
    std::vector<std::uint8_t> buf(block);
    std::uint64_t acc = 0x9f4a7c15d3cafe01ULL;
    const std::size_t max_off = span - block;
    const std::size_t buckets = (max_off / align) + 1;
    SplitMix64 rng(seed);
    for (std::size_t i = 0; i < ops; ++i) {
        const std::size_t off = static_cast<std::size_t>(rng.next_bounded(buckets)) * align;
        if (!pf.read_at(off, buf.data(), static_cast<DWORD>(buf.size()))) return 0;
        for (std::size_t j = 0; j < block; j += sample_step) {
            acc = hash_mix(acc, buf[j]);
        }
    }
    return acc;
}

std::uint64_t run_rand4k_mt_ptr(const std::uint8_t* data, std::size_t span, std::size_t ops, int threads, std::uint64_t seed) {
    if (threads < 1) threads = 1;
    if (span < 4096) return 0;
    const std::size_t pages = span / 4096;
    if (pages == 0 || ops == 0) return 0;

    std::vector<std::thread> ths;
    std::vector<std::uint64_t> sums(static_cast<std::size_t>(threads), 0);
    const std::size_t per = ops / static_cast<std::size_t>(threads);
    const std::size_t rem = ops % static_cast<std::size_t>(threads);

    for (int t = 0; t < threads; ++t) {
        const std::size_t n = per + (static_cast<std::size_t>(t) < rem ? 1 : 0);
        ths.emplace_back([&, t, n] {
            SplitMix64 rng(seed + 0x9e3779b97f4a7c15ULL * static_cast<std::uint64_t>(t + 1));
            std::uint64_t acc = 0xabcdef0123456789ULL ^ static_cast<std::uint64_t>(t);
            for (std::size_t i = 0; i < n; ++i) {
                const std::size_t page = static_cast<std::size_t>(rng.next_bounded(pages));
                const std::size_t off = page * 4096;
                for (std::size_t j = 0; j < 4096; j += 64) {
                    acc = hash_mix(acc, data[off + j]);
                }
            }
            sums[static_cast<std::size_t>(t)] = acc;
        });
    }
    for (auto& th : ths) th.join();

    std::uint64_t acc = 0;
    for (auto v : sums) acc ^= v + 0x517cc1b727220a95ULL;
    return acc;
}

std::uint64_t run_rand4k_mt_positioned(const std::filesystem::path& path, std::size_t span, std::size_t ops, int threads,
                                       std::uint64_t seed) {
    if (threads < 1) threads = 1;
    if (span < 4096) return 0;
    const std::size_t pages = span / 4096;
    if (pages == 0 || ops == 0) return 0;

    std::vector<std::thread> ths;
    std::vector<std::uint64_t> sums(static_cast<std::size_t>(threads), 0);
    const std::size_t per = ops / static_cast<std::size_t>(threads);
    const std::size_t rem = ops % static_cast<std::size_t>(threads);

    for (int t = 0; t < threads; ++t) {
        const std::size_t n = per + (static_cast<std::size_t>(t) < rem ? 1 : 0);
        ths.emplace_back([&, t, n] {
            PositionedFile pf;
            if (!pf.open(path, false, true)) {
                sums[static_cast<std::size_t>(t)] = 0;
                return;
            }
            std::vector<std::uint8_t> buf(4096);
            SplitMix64 rng(seed + 0x9e3779b97f4a7c15ULL * static_cast<std::uint64_t>(t + 1));
            std::uint64_t acc = 0xabcdef0123456789ULL ^ static_cast<std::uint64_t>(t);
            for (std::size_t i = 0; i < n; ++i) {
                const std::size_t page = static_cast<std::size_t>(rng.next_bounded(pages));
                const std::size_t off = page * 4096;
                if (!pf.read_at(off, buf.data(), static_cast<DWORD>(buf.size()))) {
                    acc ^= 0xdeadbeefULL;
                    break;
                }
                for (std::size_t j = 0; j < 4096; j += 64) {
                    acc = hash_mix(acc, buf[j]);
                }
            }
            sums[static_cast<std::size_t>(t)] = acc;
        });
    }
    for (auto& th : ths) th.join();

    std::uint64_t acc = 0;
    for (auto v : sums) acc ^= v + 0x517cc1b727220a95ULL;
    return acc;
}

std::size_t ops_for_pattern(Pattern p, std::size_t span, std::size_t max_random_ops) {
    switch (p) {
    case Pattern::SeqRead:
        return span;
    case Pattern::Stride4KRead:
        return std::max<std::size_t>(1, span / 4096);
    case Pattern::Rand64Read:
        return std::max<std::size_t>(1, std::min<std::size_t>(span / 64, max_random_ops));
    case Pattern::Rand4KRead:
    case Pattern::Rand4KReadMT:
        return std::max<std::size_t>(1, std::min<std::size_t>(span / 4096, max_random_ops));
    case Pattern::SeqWrite4K:
        return std::max<std::size_t>(1, span / 4096);
    }
    return 1;
}

std::size_t logical_bytes_for_pattern(Pattern p, std::size_t span, std::size_t max_random_ops) {
    switch (p) {
    case Pattern::SeqRead:
        return span;
    case Pattern::Stride4KRead:
        return ops_for_pattern(p, span, max_random_ops); // 1 byte per page
    case Pattern::Rand64Read:
        return ops_for_pattern(p, span, max_random_ops) * 64ULL;
    case Pattern::Rand4KRead:
    case Pattern::Rand4KReadMT:
        return ops_for_pattern(p, span, max_random_ops) * 4096ULL;
    case Pattern::SeqWrite4K:
        return ops_for_pattern(p, span, max_random_ops); // 1 byte write per page
    }
    return 0;
}

struct RunResult {
    std::size_t file_mib = 0;
    std::string mode;
    std::string pattern;
    std::string cache;
    int threads = 1;
    int repeat = 0;

    std::size_t span_bytes = 0;
    std::size_t logical_bytes = 0;
    std::size_t ops = 0;
    double setup_ms = 0;
    double run_ms = 0;
    double throughput_mib_s = 0;
    double ns_per_op = 0;
    std::uint64_t checksum = 0;
    bool ok = false;

    // memory deltas (KiB / counts)
    std::int64_t ws_setup_kib = 0;
    std::int64_t ws_timed_kib = 0;
    std::int64_t ws_total_kib = 0;
    std::int64_t private_setup_kib = 0;
    std::int64_t private_timed_kib = 0;
    std::int64_t private_total_kib = 0;
    std::int64_t pagefault_setup = 0;
    std::int64_t pagefault_timed = 0;
    std::int64_t pagefault_total = 0;
};

struct Stats {
    double mean = 0;
    double median = 0;
    double stdev = 0;
    double min = 0;
    double max = 0;
    int n = 0;
};

Stats compute_stats(std::vector<double> xs) {
    Stats s;
    if (xs.empty()) return s;
    std::sort(xs.begin(), xs.end());
    s.n = static_cast<int>(xs.size());
    s.min = xs.front();
    s.max = xs.back();
    s.mean = std::accumulate(xs.begin(), xs.end(), 0.0) / static_cast<double>(xs.size());
    if (xs.size() % 2 == 1) s.median = xs[xs.size() / 2];
    else s.median = 0.5 * (xs[xs.size() / 2 - 1] + xs[xs.size() / 2]);
    if (xs.size() > 1) {
        double var = 0;
        for (double v : xs) {
            const double d = v - s.mean;
            var += d * d;
        }
        var /= static_cast<double>(xs.size() - 1);
        s.stdev = std::sqrt(var);
    }
    return s;
}

void evict_cache_by_scanning(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::cerr << "Warning: failed to open evict file: " << path << "\n";
        return;
    }
    constexpr std::size_t kChunk = 8 * 1024 * 1024;
    std::vector<std::uint8_t> buf(kChunk);
    std::uint64_t acc = 0x7171717171717171ULL;
    while (true) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got == 0) break;
        for (std::size_t i = 0; i < got; i += 64) acc = hash_mix(acc, buf[i]);
    }
    g_sink.fetch_xor(acc, std::memory_order_relaxed);
}

bool compatible(Mode m, Pattern p) {
    if (p == Pattern::SeqWrite4K && m == Mode::Positioned) return false;
    return true;
}

RunResult run_case(const Options& opt,
                   std::size_t file_mib,
                   const std::filesystem::path& file_path,
                   Mode mode,
                   Pattern pattern,
                   CacheState cache,
                   int repeat_index) {
    RunResult r;
    r.file_mib = file_mib;
    r.mode = to_string(mode);
    r.pattern = to_string(pattern);
    r.cache = to_string(cache);
    r.repeat = repeat_index;
    r.threads = is_mt_pattern(pattern) ? std::max(1, opt.threads) : 1;

    std::error_code ec;
    const auto file_size_u64 = std::filesystem::file_size(file_path, ec);
    if (ec || file_size_u64 == 0) {
        std::cerr << "run_case file_size failed for: " << file_path << "\n";
        return r;
    }
    const std::size_t file_size = static_cast<std::size_t>(file_size_u64);
    const std::size_t span = std::min<std::size_t>(file_size, static_cast<std::size_t>(mib_to_bytes(opt.max_scan_mib)));
    r.span_bytes = span;
    r.ops = ops_for_pattern(pattern, span, opt.max_random_ops);
    r.logical_bytes = logical_bytes_for_pattern(pattern, span, opt.max_random_ops);

    if (cache == CacheState::Cold && opt.evict_mib > 0) {
        evict_cache_by_scanning(eviction_path_for(opt));
    }

    MemSnapshot m0 = take_mem_snapshot();
    const auto t_setup0 = Clock::now();

    std::optional<MMapRegion> mm;
    std::optional<std::vector<std::uint8_t>> preload;
    std::optional<PositionedFile> positioned;

    const bool writable = is_write_pattern(pattern);

    bool backend_ok = false;
    if (mode == Mode::MMap) {
        mm.emplace();
        backend_ok = mm->open(file_path, writable);
    } else if (mode == Mode::Preload) {
        preload = preload_file(file_path);
        backend_ok = preload.has_value();
    } else if (mode == Mode::Positioned) {
        positioned.emplace();
        backend_ok = positioned->open(file_path, false, pattern != Pattern::SeqRead);
    }
    const auto t_setup1 = Clock::now();
    MemSnapshot m1 = take_mem_snapshot();
    r.setup_ms = std::chrono::duration<double, std::milli>(t_setup1 - t_setup0).count();

    if (!backend_ok) {
        std::cerr << "Backend setup failed for mode=" << r.mode << " pattern=" << r.pattern << "\n";
        return r;
    }

    // warm-up only for read patterns in warm mode
    if (cache == CacheState::Warm && !is_write_pattern(pattern)) {
        std::uint64_t warm = 0;
        const std::uint64_t warm_seed = opt.seed ^ 0x5a5a5a5a5a5aULL;
        switch (pattern) {
        case Pattern::SeqRead:
            if (mode == Mode::MMap) warm = run_seq_read_ptr(mm->data(), span);
            else if (mode == Mode::Preload) warm = run_seq_read_ptr(preload->data(), span);
            else warm = run_seq_read_positioned(*positioned, span, 1U << 20U);
            break;
        case Pattern::Stride4KRead:
            if (mode == Mode::MMap) warm = run_stride_4k_ptr(mm->data(), span);
            else if (mode == Mode::Preload) warm = run_stride_4k_ptr(preload->data(), span);
            else warm = run_stride_4k_positioned(*positioned, span);
            break;
        case Pattern::Rand64Read: {
            auto ops = ops_for_pattern(pattern, span, opt.max_random_ops);
            if (mode == Mode::MMap) warm = run_rand_block_ptr(mm->data(), span, 64, 1, ops, warm_seed, 64);
            else if (mode == Mode::Preload) warm = run_rand_block_ptr(preload->data(), span, 64, 1, ops, warm_seed, 64);
            else warm = run_rand_block_positioned(*positioned, span, 64, 1, ops, warm_seed, 64);
            break;
        }
        case Pattern::Rand4KRead: {
            auto ops = ops_for_pattern(pattern, span, opt.max_random_ops);
            if (mode == Mode::MMap) warm = run_rand_block_ptr(mm->data(), span, 4096, 64, ops, warm_seed, 4096);
            else if (mode == Mode::Preload) warm = run_rand_block_ptr(preload->data(), span, 4096, 64, ops, warm_seed, 4096);
            else warm = run_rand_block_positioned(*positioned, span, 4096, 64, ops, warm_seed, 4096);
            break;
        }
        case Pattern::Rand4KReadMT: {
            auto ops = ops_for_pattern(pattern, span, opt.max_random_ops);
            if (mode == Mode::MMap) warm = run_rand4k_mt_ptr(mm->data(), span, ops, r.threads, warm_seed);
            else if (mode == Mode::Preload) warm = run_rand4k_mt_ptr(preload->data(), span, ops, r.threads, warm_seed);
            else warm = run_rand4k_mt_positioned(file_path, span, ops, r.threads, warm_seed);
            break;
        }
        case Pattern::SeqWrite4K:
            break;
        }
        g_sink.fetch_xor(warm, std::memory_order_relaxed);
    }

    MemSnapshot m2 = take_mem_snapshot();
    const auto t0 = Clock::now();

    std::uint64_t checksum = 0;
    const std::uint64_t seed = opt.seed + static_cast<std::uint64_t>(repeat_index) * 17ULL;
    switch (pattern) {
    case Pattern::SeqRead:
        if (mode == Mode::MMap) checksum = run_seq_read_ptr(mm->data(), span);
        else if (mode == Mode::Preload) checksum = run_seq_read_ptr(preload->data(), span);
        else checksum = run_seq_read_positioned(*positioned, span, 1U << 20U);
        break;

    case Pattern::Stride4KRead:
        if (mode == Mode::MMap) checksum = run_stride_4k_ptr(mm->data(), span);
        else if (mode == Mode::Preload) checksum = run_stride_4k_ptr(preload->data(), span);
        else checksum = run_stride_4k_positioned(*positioned, span);
        break;

    case Pattern::Rand64Read: {
        auto ops = ops_for_pattern(pattern, span, opt.max_random_ops);
        if (mode == Mode::MMap) checksum = run_rand_block_ptr(mm->data(), span, 64, 1, ops, seed, 64);
        else if (mode == Mode::Preload) checksum = run_rand_block_ptr(preload->data(), span, 64, 1, ops, seed, 64);
        else checksum = run_rand_block_positioned(*positioned, span, 64, 1, ops, seed, 64);
        break;
    }

    case Pattern::Rand4KRead: {
        auto ops = ops_for_pattern(pattern, span, opt.max_random_ops);
        if (mode == Mode::MMap) checksum = run_rand_block_ptr(mm->data(), span, 4096, 64, ops, seed, 4096);
        else if (mode == Mode::Preload) checksum = run_rand_block_ptr(preload->data(), span, 4096, 64, ops, seed, 4096);
        else checksum = run_rand_block_positioned(*positioned, span, 4096, 64, ops, seed, 4096);
        break;
    }

    case Pattern::Rand4KReadMT: {
        auto ops = ops_for_pattern(pattern, span, opt.max_random_ops);
        if (mode == Mode::MMap) checksum = run_rand4k_mt_ptr(mm->data(), span, ops, r.threads, seed);
        else if (mode == Mode::Preload) checksum = run_rand4k_mt_ptr(preload->data(), span, ops, r.threads, seed);
        else checksum = run_rand4k_mt_positioned(file_path, span, ops, r.threads, seed);
        break;
    }

    case Pattern::SeqWrite4K:
        if (mode == Mode::MMap) {
            checksum = run_seq_write_4k_ptr(mm->data(), span);
            if (opt.flush_mmap_on_write) mm->flush(span);
        } else if (mode == Mode::Preload) {
            checksum = run_seq_write_4k_ptr(preload->data(), span);
        }
        break;
    }

    const auto t1 = Clock::now();
    MemSnapshot m3 = take_mem_snapshot();

    g_sink.fetch_xor(checksum, std::memory_order_relaxed);
    r.checksum = checksum;
    r.run_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double sec = r.run_ms / 1000.0;
    if (sec > 0.0) {
        r.throughput_mib_s = (static_cast<double>(r.logical_bytes) / (1024.0 * 1024.0)) / sec;
    }
    if (r.ops > 0) {
        r.ns_per_op = (r.run_ms * 1e6) / static_cast<double>(r.ops);
    }

    r.ws_setup_kib = diff_u64(m1.working_set, m0.working_set) / 1024;
    r.ws_timed_kib = diff_u64(m3.working_set, m2.working_set) / 1024;
    r.ws_total_kib = diff_u64(m3.working_set, m0.working_set) / 1024;
    r.private_setup_kib = diff_u64(m1.private_usage, m0.private_usage) / 1024;
    r.private_timed_kib = diff_u64(m3.private_usage, m2.private_usage) / 1024;
    r.private_total_kib = diff_u64(m3.private_usage, m0.private_usage) / 1024;
    r.pagefault_setup = diff_u64(m1.page_faults, m0.page_faults);
    r.pagefault_timed = diff_u64(m3.page_faults, m2.page_faults);
    r.pagefault_total = diff_u64(m3.page_faults, m0.page_faults);
    r.ok = true;

    return r;
}

void write_csv(const std::filesystem::path& path, const std::vector<RunResult>& rows) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        std::cerr << "Failed to write CSV: " << path << "\n";
        return;
    }
    out
        << "file_mib,mode,pattern,cache,threads,repeat,ok,span_bytes,logical_bytes,ops,setup_ms,run_ms,throughput_mib_s,ns_per_op,"
           "checksum,ws_setup_kib,ws_timed_kib,ws_total_kib,private_setup_kib,private_timed_kib,private_total_kib,"
           "pagefault_setup,pagefault_timed,pagefault_total\n";
    for (const auto& r : rows) {
        out << r.file_mib << ','
            << r.mode << ','
            << r.pattern << ','
            << r.cache << ','
            << r.threads << ','
            << r.repeat << ','
            << (r.ok ? 1 : 0) << ','
            << r.span_bytes << ','
            << r.logical_bytes << ','
            << r.ops << ','
            << std::fixed << std::setprecision(6)
            << r.setup_ms << ','
            << r.run_ms << ','
            << r.throughput_mib_s << ','
            << r.ns_per_op << ','
            << r.checksum << ','
            << r.ws_setup_kib << ','
            << r.ws_timed_kib << ','
            << r.ws_total_kib << ','
            << r.private_setup_kib << ','
            << r.private_timed_kib << ','
            << r.private_total_kib << ','
            << r.pagefault_setup << ','
            << r.pagefault_timed << ','
            << r.pagefault_total << '\n';
    }
}

struct SummaryKey {
    std::size_t file_mib = 0;
    std::string mode;
    std::string pattern;
    std::string cache;
    int threads = 1;
    bool operator<(const SummaryKey& rhs) const {
        return std::tie(file_mib, mode, pattern, cache, threads) <
               std::tie(rhs.file_mib, rhs.mode, rhs.pattern, rhs.cache, rhs.threads);
    }
};

void print_summary(const std::vector<RunResult>& rows) {
    std::map<SummaryKey, std::vector<const RunResult*>> groups;
    for (const auto& r : rows) {
        if (!r.ok) continue;
        SummaryKey k{r.file_mib, r.mode, r.pattern, r.cache, r.threads};
        groups[k].push_back(&r);
    }

    std::cout << "\n==== Summary (grouped by size/mode/pattern/cache/threads) ====\n";
    std::cout << std::left
              << std::setw(8) << "sizeMiB"
              << std::setw(11) << "mode"
              << std::setw(18) << "pattern"
              << std::setw(6) << "cache"
              << std::setw(8) << "thr"
              << std::setw(14) << "run_ms_med"
              << std::setw(14) << "run_ms_mean"
              << std::setw(14) << "MBps_med"
              << std::setw(14) << "MBps_mean"
              << std::setw(12) << "pf_t_med"
              << std::setw(12) << "ws_t_medK"
              << std::setw(12) << "priv_t_medK"
              << '\n';

    for (const auto& [k, v] : groups) {
        std::vector<double> run_ms, mbps, pf_t, ws_t, priv_t;
        run_ms.reserve(v.size());
        mbps.reserve(v.size());
        pf_t.reserve(v.size());
        ws_t.reserve(v.size());
        priv_t.reserve(v.size());
        for (auto* r : v) {
            run_ms.push_back(r->run_ms);
            mbps.push_back(r->throughput_mib_s);
            pf_t.push_back(static_cast<double>(r->pagefault_timed));
            ws_t.push_back(static_cast<double>(r->ws_timed_kib));
            priv_t.push_back(static_cast<double>(r->private_timed_kib));
        }
        const auto s_run = compute_stats(run_ms);
        const auto s_mbps = compute_stats(mbps);
        const auto s_pf = compute_stats(pf_t);
        const auto s_ws = compute_stats(ws_t);
        const auto s_priv = compute_stats(priv_t);

        std::cout << std::left
                  << std::setw(8) << k.file_mib
                  << std::setw(11) << k.mode
                  << std::setw(18) << k.pattern
                  << std::setw(6) << k.cache
                  << std::setw(8) << k.threads
                  << std::setw(14) << std::fixed << std::setprecision(3) << s_run.median
                  << std::setw(14) << s_run.mean
                  << std::setw(14) << s_mbps.median
                  << std::setw(14) << s_mbps.mean
                  << std::setw(12) << s_pf.median
                  << std::setw(12) << s_ws.median
                  << std::setw(12) << s_priv.median
                  << '\n';
    }
}

void print_plan(const Options& o) {
    std::cout << "=== MMF Benchmark Plan ===\n";
    std::cout << "work_dir          : " << o.work_dir << "\n";
    std::cout << "file_prefix       : " << o.file_prefix << "\n";
    std::cout << "sizes_mib         : ";
    for (std::size_t i = 0; i < o.sizes_mib.size(); ++i) {
        if (i) std::cout << ",";
        std::cout << o.sizes_mib[i];
    }
    std::cout << "\n";
    std::cout << "modes             : ";
    for (std::size_t i = 0; i < o.modes.size(); ++i) {
        if (i) std::cout << ",";
        std::cout << to_string(o.modes[i]);
    }
    std::cout << "\n";
    std::cout << "patterns          : ";
    for (std::size_t i = 0; i < o.patterns.size(); ++i) {
        if (i) std::cout << ",";
        std::cout << to_string(o.patterns[i]);
    }
    std::cout << "\n";
    std::cout << "repeats           : " << o.repeats << "\n";
    std::cout << "cache states      : "
              << (o.run_cold ? "cold " : "")
              << (o.run_warm ? "warm" : "") << "\n";
    std::cout << "evict_mib         : " << o.evict_mib << "\n";
    std::cout << "max_scan_mib      : " << o.max_scan_mib << "\n";
    std::cout << "max_random_ops    : " << o.max_random_ops << "\n";
    std::cout << "threads(mt)       : " << o.threads << "\n";
    std::cout << "flush mmap writes : " << (o.flush_mmap_on_write ? "yes" : "no") << "\n";
    std::cout << "csv path          : " << o.csv_path << "\n";
    std::cout << "==========================\n\n";
}

} // namespace

int main(int argc, char** argv) {
    const Options opt = parse_options(argc, argv);
    print_plan(opt);

    std::error_code ec;
    std::filesystem::create_directories(opt.work_dir, ec);
    if (ec) {
        std::cerr << "Failed to create work dir: " << opt.work_dir << "\n";
        return 2;
    }

    std::cout << "[1/4] Preparing dataset files...\n";
    for (std::size_t mib : opt.sizes_mib) {
        const auto path = dataset_path_for(opt, mib);
        const auto size = mib_to_bytes(mib);
        const auto seed = opt.seed + static_cast<std::uint64_t>(mib) * 1315423911ULL;
        std::cout << "  - " << path << " (" << mib << " MiB)";
        if (!ensure_random_file(path, size, seed, opt.force_regen)) {
            std::cout << " [FAILED]\n";
            return 2;
        }
        std::cout << " [OK]\n";
    }
    if (opt.run_cold && opt.evict_mib > 0) {
        const auto evict = eviction_path_for(opt);
        const auto evict_size = mib_to_bytes(opt.evict_mib);
        std::cout << "  - " << evict << " (" << opt.evict_mib << " MiB, cold-cache thrash file)";
        if (!ensure_random_file(evict, evict_size, opt.seed ^ 0x8badf00dULL, opt.force_regen)) {
            std::cout << " [FAILED]\n";
            return 2;
        }
        std::cout << " [OK]\n";
    }

    std::cout << "\n[2/4] Running benchmark matrix...\n";
    std::vector<RunResult> rows;
    rows.reserve(static_cast<std::size_t>(opt.sizes_mib.size()) *
                 static_cast<std::size_t>(opt.modes.size()) *
                 static_cast<std::size_t>(opt.patterns.size()) *
                 static_cast<std::size_t>(opt.repeats) * 2ULL);

    const auto tmp_dir = opt.work_dir / "tmp_write_cases";
    std::filesystem::create_directories(tmp_dir, ec);

    std::size_t case_idx = 0;
    std::size_t total_cases = 0;
    for (const auto s : opt.sizes_mib) {
        for (const auto m : opt.modes) {
            for (const auto p : opt.patterns) {
                if (!compatible(m, p)) continue;
                if (is_mt_pattern(p) && opt.threads < 2) continue;
                const int states = (opt.run_cold ? 1 : 0) + (opt.run_warm ? 1 : 0);
                total_cases += static_cast<std::size_t>(states * opt.repeats);
            }
        }
    }

    for (std::size_t mib : opt.sizes_mib) {
        const auto base_file = dataset_path_for(opt, mib);
        for (Mode m : opt.modes) {
            for (Pattern p : opt.patterns) {
                if (!compatible(m, p)) continue;
                if (is_mt_pattern(p) && opt.threads < 2) continue;

                std::vector<CacheState> states;
                if (opt.run_cold) states.push_back(CacheState::Cold);
                if (opt.run_warm) states.push_back(CacheState::Warm);

                for (CacheState cs : states) {
                    for (int rep = 1; rep <= opt.repeats; ++rep) {
                        ++case_idx;
                        std::filesystem::path run_file = base_file;
                        std::filesystem::path tmp_copy;

                        if (is_write_pattern(p)) {
                            std::ostringstream oss;
                            oss << "w_" << mib << "MiB_" << to_string(m) << "_" << to_string(p)
                                << "_" << to_string(cs) << "_r" << rep << ".bin";
                            tmp_copy = tmp_dir / oss.str();
                            std::filesystem::copy_file(base_file, tmp_copy, std::filesystem::copy_options::overwrite_existing, ec);
                            if (ec) {
                                std::cerr << "copy_file failed for write case: " << ec.message() << "\n";
                                continue;
                            }
                            run_file = tmp_copy;
                        }

                        std::cout << "[" << case_idx << "/" << total_cases << "] "
                                  << mib << "MiB "
                                  << to_string(m) << " "
                                  << to_string(p) << " "
                                  << to_string(cs) << " rep=" << rep << " ... ";

                        RunResult rr = run_case(opt, mib, run_file, m, p, cs, rep);
                        rows.push_back(rr);

                        if (rr.ok) {
                            std::cout << "run_ms=" << std::fixed << std::setprecision(3) << rr.run_ms
                                      << " MB/s=" << rr.throughput_mib_s
                                      << " pf_timed=" << rr.pagefault_timed
                                      << " ws_timed_kib=" << rr.ws_timed_kib
                                      << "\n";
                        } else {
                            std::cout << "FAILED\n";
                        }

                        if (is_write_pattern(p) && !opt.keep_write_copies && !tmp_copy.empty()) {
                            std::filesystem::remove(tmp_copy, ec);
                        }
                    }
                }
            }
        }
    }

    std::cout << "\n[3/4] Writing CSV...\n";
    write_csv(opt.csv_path.is_absolute() ? opt.csv_path : (opt.work_dir / opt.csv_path), rows);

    std::cout << "[4/4] Printing summary...\n";
    print_summary(rows);

    std::cout << "\nDone. sink=" << g_sink.load(std::memory_order_relaxed) << "\n";
    return 0;
}

