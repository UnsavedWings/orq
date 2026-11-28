/**
 * @file util.h
 * @brief Helpers to measure the cost of secure operations (mainly methods of
 * `ASharedVector` and `BSharedVector`) as a function of share type and vector
 * length.
 *
 * Three metrics are collected for every measured block (see `Metrics`):
 *  - total wall-clock time,
 *  - communication time, from `thread_stopwatch` (requires `-DINSTRUMENT_THREADS=ON`),
 *  - number of communication rounds, from the workers' communicators.
 *
 * NOTE on rounds: a communicator counts one round per message it sends, and the
 * runtime splits a vector into batches that each send their own messages. The
 * reported count therefore equals the protocol's round complexity only when
 * every worker processes a single batch, e.g. `-t 1 -b <large>`. With the
 * default batching it grows with the vector length.
 *
 * Every measured block runs on all parties (the operations are collective);
 * only party 0 prints.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "orq.h"

#ifdef MPC_USE_MPI_COMMUNICATOR
#include <mpi.h>
#endif

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

namespace metrics {

namespace ts = orq::instrumentation::thread_stopwatch;

// ------------------------------------------------------------------------- //
//                              Synchronization                              //
// ------------------------------------------------------------------------- //

/**
 * @brief Synchronize all parties, so that every party starts a measurement at
 * (roughly) the same time. No-op if the MPI communicator is not in use.
 */
inline void barrier() {
#ifdef MPC_USE_MPI_COMMUNICATOR
    MPI_Barrier(MPI_COMM_WORLD);
#endif
}

/**
 * @brief Block party 0 until Enter is pressed (e.g. to attach a profiler), then
 * synchronize all parties.
 */
inline void pause_for_keypress() {
    if (runTime->getPartyID() == 0) {
        std::cout << "\nPress Enter to continue...";
        std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    barrier();
}

// ------------------------------------------------------------------------- //
//                                Measurement                                //
// ------------------------------------------------------------------------- //

/**
 * @brief Whether communication time is actually recorded. Without
 * `INSTRUMENT_THREADS`, `InstrumentBlock` is a no-op and comm time is always 0.
 */
#ifdef INSTRUMENT_THREADS
inline constexpr bool COMM_TIME_AVAILABLE = true;
#else
inline constexpr bool COMM_TIME_AVAILABLE = false;
#endif

/**
 * @brief Cost of one measured block, as observed by the local party.
 */
struct Metrics {
    double time_s = 0;  ///< wall-clock time
    double comm_s = 0;  ///< communication time of the busiest thread (see `ts::collect_max`)
    size_t rounds = 0;  ///< communication rounds of the busiest worker (see note above)
};

/**
 * @brief Number of communication rounds performed so far by each worker.
 */
inline std::vector<size_t> get_comm_rounds() {
    std::vector<size_t> rounds;
    rounds.reserve(runTime->workers.size());
    for (const auto& w : runTime->workers) rounds.push_back(w.getCommunicator()->getRounds());
    return rounds;
}

/**
 * @brief Largest per-worker increase between two `get_comm_rounds()` snapshots.
 * Using the maximum (rather than worker 0) matters for small vectors, where
 * some workers may get no batch at all.
 */
inline size_t max_rounds_delta(const std::vector<size_t>& before, const std::vector<size_t>& after) {
    size_t max = 0;
    for (size_t i = 0; i < before.size(); ++i) max = std::max(max, after[i] - before[i]);
    return max;
}

/**
 * @brief Run `function` and return its cost. Must be called by all parties.
 *
 * Resets the `COMM` counters of `thread_stopwatch`, so nested or concurrent use
 * of those counters is not supported.
 */
template <typename Func>
Metrics measure(Func&& function) {
    barrier();
    ts::reset(ts::Label::COMM);
    const auto rounds_before = get_comm_rounds();
    const auto start = std::chrono::steady_clock::now();

    std::invoke(std::forward<Func>(function));

    const auto end = std::chrono::steady_clock::now();
    return Metrics{
        .time_s = std::chrono::duration<double>(end - start).count(),
        .comm_s = static_cast<double>(ts::collect_max(ts::Label::COMM)) * 1e-9,
        .rounds = max_rounds_delta(rounds_before, get_comm_rounds()),
    };
}

// ------------------------------------------------------------------------- //
//                                  Output                                   //
// ------------------------------------------------------------------------- //

inline constexpr int NAME_WIDTH = 22;
inline constexpr int NUM_WIDTH = 12;

/**
 * @brief Human-readable name of a share type.
 */
template <typename Share>
constexpr const char* share_name() {
    if constexpr (std::is_same_v<Share, int8_t>) return "int8_t";
    else if constexpr (std::is_same_v<Share, int16_t>) return "int16_t";
    else if constexpr (std::is_same_v<Share, int32_t>) return "int32_t";
    else if constexpr (std::is_same_v<Share, int64_t>) return "int64_t";
    else if constexpr (std::is_same_v<Share, __int128_t>) return "__int128_t";
    else return "unknown";
}

/**
 * @brief Print a section title followed by the table header.
 */
inline void print_header(const std::string& title) {
    single_cout("\n" << title);
    single_cout(std::left << std::setw(NAME_WIDTH) << "operation" << std::right
                          << std::setw(NUM_WIDTH) << "time [ms]" << std::setw(NUM_WIDTH)
                          << "comm [ms]" << std::setw(NUM_WIDTH) << "rounds");
}

/**
 * @brief Print one table row. Comm time is shown as `-` if it is not recorded.
 */
inline void print_row(const std::string& name, const Metrics& m) {
    std::ostringstream comm;
    if constexpr (COMM_TIME_AVAILABLE) {
        comm << std::fixed << std::setprecision(3) << m.comm_s * 1e3;
    } else {
        comm << "-";
    }
    single_cout(std::left << std::setw(NAME_WIDTH) << name << std::right << std::fixed
                          << std::setprecision(3) << std::setw(NUM_WIDTH) << m.time_s * 1e3
                          << std::setw(NUM_WIDTH) << comm.str() << std::setw(NUM_WIDTH)
                          << m.rounds);
}

/**
 * @brief Measure `function` and print its cost as a single row.
 */
template <typename Func>
Metrics print_metrics(const std::string& name, Func&& function) {
    const auto m = measure(std::forward<Func>(function));
    print_row(name, m);
    return m;
}

// ------------------------------------------------------------------------- //
//                               Input data                                  //
// ------------------------------------------------------------------------- //

/**
 * @brief Powers of two `2^min_exp, 2^(min_exp + step), ...` up to `2^max_exp`.
 */
inline std::vector<size_t> pow2_sizes(const size_t min_exp, const size_t max_exp,
                                      const size_t step = 1) {
    std::vector<size_t> sizes;
    for (size_t e = min_exp; e <= max_exp; e += step) sizes.push_back(size_t{1} << e);
    return sizes;
}

/**
 * @brief Plaintext operands `(x, y)` such that `y` is in `[1, sqrt(max))` and `x`
 * is a multiple of `y`, so that `x / y` is exact and no product overflows.
 * Generated by party 0 only; other parties get zeros (only party 0's input is
 * used by `secret_share_*(..., 0)`).
 */
template <typename Share>
std::pair<orq::Vector<Share>, orq::Vector<Share>> make_division_operands(const size_t size) {
    using U = std::make_unsigned_t<Share>;
    const auto scale = static_cast<U>(std::sqrt(static_cast<double>(std::numeric_limits<Share>::max())));

    orq::Vector<U> r1(size), r2(size);
    runTime->populateLocalRandom(r1);
    runTime->populateLocalRandom(r2);

    orq::Vector<Share> x(size), y(size);
    for (size_t i = 0; i < size; ++i) {
        const U d = r1[i] % (scale - 1) + 1;
        const U q = r2[i] % (scale - 1) + 1;
        y[i] = static_cast<Share>(d);
        x[i] = static_cast<Share>(d * q);
    }
    return {std::move(x), std::move(y)};
}

// ------------------------------------------------------------------------- //
//                              Operation sets                               //
// ------------------------------------------------------------------------- //

/**
 * @brief A named, self-contained operation. The closure owns its operands, so
 * an `OpList` can safely outlive the function that built it.
 */
struct Op {
    std::string name;
    std::function<void()> run;
};
using OpList = std::vector<Op>;

/**
 * @brief Public constant used by the `(vector, constant)` operations. Odd and
 * non-zero, so it is a valid public divisor.
 */
template <typename Share>
inline constexpr Share PUBLIC_CONST = 7;

/**
 * @brief Operands shared by all closures of one `OpList`. `a`, `b` are inputs and
 * are never modified; in-place operations act on `c`, a scratch copy of `a`.
 */
template <typename V>
struct Operands {
    V a, b, c;
};

/**
 * @brief Operations on boolean shares (`BSharedVector<Share>`).
 */
template <typename Share>
OpList make_bool_ops(const size_t size) {
    using B = BSharedVector<Share>;
    auto [x, y] = make_division_operands<Share>(size);
    auto s = std::make_shared<Operands<B>>(Operands<B>{
        B(secret_share_b(x, 0)), B(secret_share_b(y, 0)), B(secret_share_b(x, 0))});
    // `static` so the lambdas can use them without capturing.
    static constexpr Share k = PUBLIC_CONST<Share>;
    static constexpr int shift = 1;

    // `(void)` discards the returned unique_ptr; we only care about the cost.
    return {
        // bitwise
        {"^(B, B)", [s] { (void)(s->a ^ s->b); }},
        {"^(B, s)", [s] { (void)(s->a ^ k); }},
        {"^=(B, B)", [s] { s->c ^= s->b; }},
        {"&(B, B)", [s] { (void)(s->a & s->b); }},
        {"&(B, s)", [s] { (void)(s->a & k); }},
        {"&=(B, B)", [s] { s->c &= s->b; }},
        {"|(B, B)", [s] { (void)(s->a | s->b); }},
        {"|=(B, B)", [s] { s->c |= s->b; }},
        {"~(B)", [s] { (void)(~s->a); }},
        {"!(B)", [s] { (void)(!s->a); }},
        {"inplace_invert(B)", [s] { s->c.inplace_invert(); }},
        {"mask(B, s)", [s] { s->c.mask(k); }},
        // set_bits(B, s) omitted: EVector has no set_bits, so it does not compile.

        // shifts
        {"<<(B, i)", [s] { (void)(s->a << shift); }},
        {">>(B, i)", [s] { (void)(s->a >> shift); }},
        {"<<=(B, i)", [s] { s->c <<= shift; }},
        {">>=(B, i)", [s] { s->c >>= shift; }},

        // comparisons
        {"==(B, B)", [s] { (void)(s->a == s->b); }},
        {"!=(B, B)", [s] { (void)(s->a != s->b); }},
        {"<(B, B)", [s] { (void)(s->a < s->b); }},
        {"<=(B, B)", [s] { (void)(s->a <= s->b); }},
        {">(B, B)", [s] { (void)(s->a > s->b); }},
        {">=(B, B)", [s] { (void)(s->a >= s->b); }},
        {"ltz(B)", [s] { (void)s->a.ltz(); }},

        // arithmetic (boolean circuits)
        {"+(B, B)", [s] { (void)(s->a + s->b); }},
        {"+=(B, B)", [s] { s->c += s->b; }},
        {"-(B, B)", [s] { (void)(s->a - s->b); }},
        {"-=(B, B)", [s] { s->c -= s->b; }},
        {"-(B)", [s] { (void)(-s->a); }},
        {"/(B, B)", [s] { (void)(s->a / s->b); }},

        // bit-level
        {"popcount(B)", [s] { (void)s->a.popcount(); }},
        {"count_nonzero(B)", [s] { (void)s->a.count_nonzero(); }},
        {"shuffle(B)", [s] { s->c.shuffle(); }},

        // conversions
        {"b2a(B)", [s] { (void)s->a.b2a(); }},
        {"b2a_bit(B)", [s] { (void)s->a.b2a_bit(); }},
        {"open(B)", [s] { (void)s->a.open(); }},
    };
}

/**
 * @brief Operations on arithmetic shares (`ASharedVector<Share>`).
 */
template <typename Share>
OpList make_arith_ops(const size_t size) {
    using A = ASharedVector<Share>;
    auto [x, y] = make_division_operands<Share>(size);
    auto s = std::make_shared<Operands<A>>(Operands<A>{
        A(secret_share_a(x, 0)), A(secret_share_a(y, 0)), A(secret_share_a(x, 0))});
    static constexpr Share k = PUBLIC_CONST<Share>;

    return {
        // (vector, vector)
        {"+(A, A)", [s] { (void)(s->a + s->b); }},
        {"-(A, A)", [s] { (void)(s->a - s->b); }},
        {"*(A, A)", [s] { (void)(s->a * s->b); }},
        {"/(A, A)", [s] { (void)(s->a / s->b); }},
        {"+=(A, A)", [s] { s->c += s->b; }},
        {"-=(A, A)", [s] { s->c -= s->b; }},
        {"*=(A, A)", [s] { s->c *= s->b; }},

        // (vector, public constant)
        {"+(A, s)", [s] { (void)(s->a + k); }},
        {"-(A, s)", [s] { (void)(s->a - k); }},
        {"*(A, s)", [s] { (void)(s->a * k); }},
        {"/(A, s)", [s] { (void)(s->a / k); }},
        {"*(A, fp)", [s] { (void)(s->a * 1.15); }},
        {"+=(A, s)", [s] { s->c += k; }},
        {"-=(A, s)", [s] { s->c -= k; }},
        {"*=(A, s)", [s] { s->c *= k; }},

        // unary
        {"-(A)", [s] { (void)(-s->a); }},
        {"inplace_invert(A)", [s] { s->c.inplace_invert(); }},

        // aggregation
        {"dot_product(A, A, 1)", [s] { (void)s->a.dot_product(s->b, 1); }},

        // conversions
        {"a2b(A)", [s] { (void)s->a.a2b(); }},
        {"open(A)", [s] { (void)s->a.open(); }},
    };
}

// ------------------------------------------------------------------------- //
//                                  Runners                                  //
// ------------------------------------------------------------------------- //

/**
 * @brief Measure every operation in `ops` and print one table.
 *
 * @return the metrics, in the order of `ops`
 */
inline std::vector<Metrics> run_ops(const std::string& title, const OpList& ops) {
    print_header(title);
    std::vector<Metrics> results;
    results.reserve(ops.size());
    for (const auto& [name, run] : ops) {
        results.push_back(print_metrics(name, run));
    }
    return results;
}

/**
 * @brief Call `fn(std::type_identity<Share>{}, size)` for every `Share` in
 * `Shares...` and every `size` in `sizes` (share type in the outer loop).
 *
 * Example:
 * ```
 * for_each_share_and_size<int32_t, int64_t>(sizes, [](auto tag, size_t n) {
 *     using Share = typename decltype(tag)::type;
 *     ...
 * });
 * ```
 */
template <typename... Shares, typename Fn>
void for_each_share_and_size(const std::vector<size_t>& sizes, Fn&& fn) {
    (
        [&] {
            for (const auto size : sizes) fn(std::type_identity<Shares>{}, size);
        }(),
        ...);
}

/**
 * @brief Title for a table of `kind` operations on `size` elements of type `Share`.
 */
template <typename Share>
std::string table_title(const std::string& kind, const size_t size) {
    return kind + " | " + share_name<Share>() + " (" + std::to_string(8 * sizeof(Share)) +
           "b) | n = " + std::to_string(size);
}

/**
 * @brief Run all `BSharedVector` operations for every share type and size.
 */
template <typename... Shares>
void run_bool_suite(const std::vector<size_t>& sizes) {
    for_each_share_and_size<Shares...>(sizes, [](auto tag, const size_t size) {
        using Share = typename decltype(tag)::type;
        run_ops(table_title<Share>("Boolean", size), make_bool_ops<Share>(size));
    });
}

/**
 * @brief Run all `ASharedVector` operations for every share type and size.
 */
template <typename... Shares>
void run_arith_suite(const std::vector<size_t>& sizes) {
    for_each_share_and_size<Shares...>(sizes, []([[maybe_unused]] auto tag, const size_t size) {
        using Share = typename decltype(tag)::type;
        run_ops(table_title<Share>("Arithmetic", size), make_arith_ops<Share>(size));
    });
}

}  // namespace metrics
