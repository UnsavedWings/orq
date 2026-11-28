#pragma once

#include <unistd.h>

#include <array>
#include <cassert>
#include <cstdint>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono;

// TODO: maybe move these to utility file or something

/**
 * @brief Execute the command cmd and return its output
 *
 * @param cmd command to run
 * @return std::string stdout from the command
 */
inline std::string exec(const char* cmd) {
    std::array<char, 128> buffer{};
    std::string result;
    const std::unique_ptr<FILE, int (*)(FILE*)> pipe(popen(cmd, "r"), pclose);
    if (!pipe) {
        throw std::runtime_error("popen() failed!");
    }
    while (fgets(buffer.data(), buffer.size(), pipe.get()) != nullptr) {
        result += buffer.data();
    }
    return result;
}

/**
 * @brief Prepend a hash (`#`) to each line on the input `str` and return the
 * new string. Does not modify its input.
 *
 * @param str
 * @return std::string
 */
inline std::string prependHash(const std::string& str) {
    std::string result;
    std::istringstream stream(str);
    std::string line;
    while (std::getline(stream, line)) {
        result += "# " + line + "\n";
    }
    return result;
}

#ifndef HOST_NAME_MAX
#define HOST_NAME_MAX 256
#endif

/**
 * @brief Get the hostname of this machine. Returns only the first
 * `HOST_NAME_MAX` characters of the host name. This value defaults to 256 but
 * can be increased with a compile-time define.
 *
 * @return std::string
 */
inline std::string hostname() {
    char host_name[HOST_NAME_MAX];
    const int ret = gethostname(host_name, HOST_NAME_MAX);
    if (ret != 0) {
        std::cerr << "error: could not get hostname (" << ret << ")\n";
        exit(1);
    }
    return std::string(host_name);
}

namespace orq::instrumentation::thread_stopwatch {

/**
 * @brief Category of an instrumented block. Time is aggregated per thread per label.
 */
enum class Label : uint8_t {
    NONE,
    COMM,
    WAIT,
    COUNT  // not a real label: the number of labels, used to size arrays
};
inline constexpr size_t NUM_LABELS = static_cast<size_t>(Label::COUNT);

// At most 256 workers, plus the main thread.
inline constexpr size_t MAX_WORKERS = 256;
inline constexpr size_t MAX_SLOTS = MAX_WORKERS + 1;

/**
 * @brief Per-thread accumulators. Each thread writes only to its own slot, so
 * there is no insertion into shared structures and no write/write races.
 * Padded to a cache line to avoid false sharing between threads.
 */
struct alignas(64) Slot {
    std::array<std::atomic_uint64_t, NUM_LABELS> ns{};
};

/**
 * @brief Slot 0 is the main thread; slot `i + 1` is worker `i`. Statically
 * allocated, so it is valid from program start and never reallocates.
 */
inline std::array<Slot, MAX_SLOTS> slots{};

/**
 * @brief Slot index of the current thread. Defaults to 0 (main thread); workers
 * set it once with `bind_worker`.
 */
inline thread_local size_t tl_slot = 0;

/**
 * @brief Bind the calling thread to the slot of worker `worker_id`. Call once
 * at the start of the worker's thread function.
 */
inline void bind_worker(const int worker_id) {
    assert(worker_id >= 0 && static_cast<size_t>(worker_id) < MAX_WORKERS);
    tl_slot = static_cast<size_t>(worker_id) + 1;
}

/**
 * @brief Get the current time of `steady_clock` as a time point.
 */
inline auto get_now() { return steady_clock::now(); }

inline auto get_duration_ns(const time_point<steady_clock>& start,
                            const time_point<steady_clock>& end) {
    return duration_cast<nanoseconds>(end - start).count();
}

/**
 * @brief Human-readable name of a label, used in the CSV output.
 */
inline const char* label_name(const Label label) {
    switch (label) {
        case Label::NONE:
            return "none";
        case Label::COMM:
            return "comm";
        case Label::WAIT:
            return "wait";
        default:
            return "unknown";
    }
}

/**
 * @brief Write the accumulated timing data to `thread-<pid>-out.csv`. Only party
 * 0 writes. The file starts with `#`-prefixed metadata (host, command line, git
 * state), followed by one row per (thread, label) with a non-zero total:
 *
 *   thread,label,elapsed_ns
 *
 * `thread` is the slot index: 0 is the main thread, `i + 1` is worker `i`.
 * Does not reset the counters.
 *
 * @param pid party id
 */
inline void write(const int pid = 0) {
    if (pid != 0) {
        return;
    }

    const auto host = hostname();

    const auto filename = "thread-" + std::to_string(getpid()) + "-out.csv";
    std::ofstream csv(filename);
    if (!csv.is_open()) {
        std::cerr << "Could not open csv file " << filename << " for thread timeline output\n";
        return;
    }

    // Write `# key: value`, making sure the line is newline-terminated even if
    // the command produced no output (e.g. `nproc` on macOS, git outside a repo).
    auto meta = [&csv](const char* key, const std::string& value) {
        csv << "# " << key << ": " << (value.empty() ? "unavailable\n" : value);
        if (!value.empty() && value.back() != '\n') csv << "\n";
    };

    // output meta
    csv << "# host: " << host << std::endl;
    meta("nproc", exec("nproc 2>/dev/null"));
#ifdef PROTOCOL_NUM
    csv << "# protocol: " << PROTOCOL_NUM << std::endl;
#endif

    csv << "# cmdline: ";
    std::ifstream cmdlineFile("/proc/self/cmdline", std::ios::binary);
    if (cmdlineFile) {
        std::vector<char> cmdline((std::istreambuf_iterator<char>(cmdlineFile)),
                                  std::istreambuf_iterator<char>());

        // Replace all null characters with spaces
        std::ranges::replace(cmdline, '\0', ' ');

        csv << std::string(cmdline.begin(), cmdline.end()) << std::endl;
    } else {
        csv << "unavailable" << std::endl;
    }

    try {
        const std::string gitCommit = exec("git rev-parse HEAD 2>/dev/null");
        const std::string gitBranch = exec("git rev-parse --abbrev-ref HEAD 2>/dev/null");
        const std::string gitStatus = exec("git status --porcelain 2>/dev/null");

        meta("branch", gitBranch);
        meta("commit", gitCommit);

        if (gitStatus.empty()) {
            csv << "# status: clean" << std::endl;
        } else {
            csv << "# status: " << std::endl;
            csv << prependHash(gitStatus);
        }
    } catch (const std::exception& e) {
        csv << "# git failure: " << e.what() << std::endl;
    }

    csv << "#\nthread,label,elapsed_ns\n";

    for (size_t t = 0; t < MAX_SLOTS; ++t) {
        for (size_t l = 0; l < NUM_LABELS; ++l) {
            const uint64_t ns = slots[t].ns[l].load(std::memory_order_relaxed);
            if (ns != 0) {
                csv << t << "," << label_name(static_cast<Label>(l)) << "," << ns << "\n";
            }
        }
    }

    csv.close();

    std::cout << host << ": wrote to " << filename << "\n";
}

/**
 * @brief Sum the time (in nanoseconds) recorded under `label` across all
 * threads. Does not modify the counters; see `reset`.
 */
inline uint64_t collect(const Label label) {
    uint64_t total = 0;
    for (const auto& [ns] : slots) {
        total += ns[static_cast<size_t>(label)].load(std::memory_order_relaxed);
    }
    return total;
}

/**
 * @brief Largest time (in nanoseconds) recorded under `label` by any single
 * thread. When workers run in parallel this approximates the time `label`
 * contributed to wall-clock time, unlike `collect`, which sums across threads.
 */
inline uint64_t collect_max(const Label label) {
    uint64_t max = 0;
    for (const auto& [ns] : slots) {
        max = std::max(max, ns[static_cast<size_t>(label)].load(std::memory_order_relaxed));
    }
    return max;
}

/**
 * @brief Return the communication time (seconds, summed over all threads)
 * accumulated since the last call, and reset the `COMM` counters. Intended for
 * interval profiling (see `BEGIN_TABLE_PROFILING`). Returns 0 on parties other
 * than 0, which are not profiled.
 *
 * Call from the main thread after the runtime has synchronized with the
 * workers.
 */
inline double comm_seconds(const int pid = 0) {
    if (pid != 0) return 0;

    uint64_t total_ns = 0;
    for (auto& [ns] : slots) {
        total_ns += ns[static_cast<size_t>(Label::COMM)].exchange(0, std::memory_order_relaxed);
    }
    return static_cast<double>(total_ns) / 1e9;
}

/**
 * @brief Reset the counters for `label` to 0 in all threads.
 */
inline void reset(const Label label) {
    for (auto& [ns] : slots) {
        ns[static_cast<size_t>(label)].store(0, std::memory_order_relaxed);
    }
}

/**
 * @brief Reset the counters for all labels to 0 in all threads.
 */
inline void reset() {
    for (auto& [ns] : slots) {
        for (auto& c : ns) c.store(0, std::memory_order_relaxed);
    }
}

/**
 * @brief A utility class to measure the time taken in a given C++ code block.
 * Instantiate a named instance at, or near, the start of a block. The
 * constructor records the current time; the destructor adds the elapsed time to
 * the calling thread's slot under the given `Label`.
 *
 * WARNING: without an object name, the compiler will immediately destroy the
 * object, and no timing information will be available. That is,
 * ```
 * InstrumentBlock _ib{Label::WAIT};
 * ```
 * works, but
 * ```
 * InstrumentBlock{Label::WAIT};
 * ```
 * will not.
 */
class InstrumentBlock {
   public:
    // Kept for source compatibility with `InstrumentBlock::Label`.
    using Label = thread_stopwatch::Label;

#ifdef INSTRUMENT_THREADS
    explicit InstrumentBlock(const Label label = Label::NONE)
        : start(get_now()), label(label) {}

    ~InstrumentBlock() {
        const auto d = get_duration_ns(start, get_now());
        slots[tl_slot].ns[static_cast<size_t>(label)].fetch_add(
            static_cast<uint64_t>(d), std::memory_order_relaxed);
    }

   private:
    const time_point<steady_clock> start;
    const Label label;
#else
    /**
     * @brief No-op when INSTRUMENT_THREADS is not defined, so instrumentation
     * can stay in the codebase without cost.
     */
    template <typename... T>
    explicit InstrumentBlock([[maybe_unused]] T... args) {}
#endif
};
}  // namespace orq::instrumentation::thread_stopwatch
