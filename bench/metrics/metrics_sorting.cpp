/**
 * @file metrics_sorting.cpp
 * @brief Cost (rounds, total time, communication time) of the table sorting
 * protocols as a function of
 *  - the number of columns in the table,
 *  - the number of columns to sort by,
 *  - the number of rows (column length).
 *
 * One table is printed per (num columns, num sort columns) pair; each row is a
 * (protocol, number of rows) combination.
 *
 * Optional arguments (otherwise a default sweep is used):
 *   --num-columns/-nc N       only this table width
 *   --num-sort-columns/-ns S  only this number of sort keys (must be <= N)
 *   --min-exp/-minexp E       smallest table length is 2^E (default 5)
 *   --max-exp/-maxexp E       largest table length is 2^E (default 14)
 *
 * Bitonic merge is not a full sort: it merges two sorted halves (power-of-two
 * length only), so its input halves are pre-sorted in plaintext. Its table
 * sizes must be powers of two, which `pow2_sizes` guarantees.
 *
 * For rounds equal to the protocol's round complexity, run with a single worker
 * and a single batch (e.g. `-t 1 -b <large>`), see `util.h`.
 */
#include "orq.h"
#include "util.h"

#include <algorithm>
#include <numeric>

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

using Share = int32_t;

namespace {

struct Protocol {
    const char* name;
    orq::SortingProtocol protocol;
};

const std::vector<Protocol> PROTOCOLS = {
    {"network", orq::SortingProtocol::NETWORK},
    {"quicksort", orq::SortingProtocol::QUICKSORT},
    {"radixsort", orq::SortingProtocol::RADIXSORT},
    {"bitonicmerge", orq::SortingProtocol::BITONICMERGE},
};

/**
 * @brief Reorder rows so that each half of the table is sorted (ascending,
 * lexicographically) on the first `num_sort_columns` columns. This is the input
 * precondition of bitonic merge.
 */
void sort_halves(std::vector<orq::Vector<Share>>& data, const size_t num_sort_columns) {
    const size_t size = data[0].size();
    std::vector<size_t> idx(size);
    std::iota(idx.begin(), idx.end(), 0);

    auto less = [&](size_t a, size_t b) {
        for (size_t c = 0; c < num_sort_columns; ++c) {
            if (data[c][a] != data[c][b]) return data[c][a] < data[c][b];
        }
        return false;
    };
    const auto mid = idx.begin() + size / 2;
    std::sort(idx.begin(), mid, less);
    std::sort(mid, idx.end(), less);

    for (auto& col : data) {
        orq::Vector<Share> sorted(size);
        for (size_t i = 0; i < size; ++i) sorted[i] = col[idx[i]];
        col = std::move(sorted);
    }
}

/**
 * @brief Secret-shared table of random data with columns "[0]" ... "[num_columns - 1]".
 * If `sorted_halves`, both halves are sorted on the first `num_sort_columns` columns.
 * Built outside of the measured block.
 */
EncodedTable<Share> make_table(const size_t num_columns, const size_t size,
                               const bool sorted_halves, const size_t num_sort_columns) {
    std::vector<orq::Vector<Share>> data;
    std::vector<std::string> schema;
    for (size_t c = 0; c < num_columns; ++c) {
        data.emplace_back(size);
        runTime->populateLocalRandom(data.back());
        schema.push_back("[" + std::to_string(c) + "]");
    }
    if (sorted_halves) sort_halves(data, num_sort_columns);
    return secret_share(data, schema);
}

/**
 * @brief Sort by the first `num_sort_columns` columns (ascending). All remaining
 * columns are carried along as payload.
 */
std::vector<std::pair<std::string, SortOrder>> make_spec(const size_t num_sort_columns) {
    std::vector<std::pair<std::string, SortOrder>> spec;
    for (size_t c = 0; c < num_sort_columns; ++c) {
        spec.emplace_back("[" + std::to_string(c) + "]", ASC);
    }
    return spec;
}

void run_config(const size_t num_columns, const size_t num_sort_columns,
                const std::vector<size_t>& sizes) {
    metrics::print_header("Table sort | " + std::string(metrics::share_name<Share>()) +
                          " | columns = " + std::to_string(num_columns) +
                          " | sort columns = " + std::to_string(num_sort_columns));

    const auto spec = make_spec(num_sort_columns);
    for (const auto& [name, protocol] : PROTOCOLS) {
        const bool merge = protocol == orq::SortingProtocol::BITONICMERGE;
        for (const auto size : sizes) {
            // bitonic merge needs two sorted halves, hence at least 2 rows
            if (merge && size < 2) continue;

            // sorting is in place, so every measurement gets a fresh table
            auto table = make_table(num_columns, size, merge, num_sort_columns);
            metrics::print_metrics(std::string(name) + " n=" + std::to_string(size),
                                   [&] { table.sort(spec, protocol); });
        }
    }
}

}  // namespace

int main(const int argc, char** argv) {
    orq_init(argc, argv);

    for (size_t column_count = 1; column_count < 16; ++column_count)
    {
        for (size_t sort_column_count = 1; sort_column_count < column_count; ++sort_column_count)
        {
            const auto sizes = metrics::pow2_sizes(2, 15);

            run_config(column_count, sort_column_count, sizes);
        }
    }

    // const auto arg_columns = runTime->getArg<size_t>("num-columns", "nc", 0);
    // const auto arg_sort_columns = runTime->getArg<size_t>("num-sort-columns", "ns", 0);
    // const auto min_exp = runTime->getArg<size_t>("min-exp", "minexp", 5);
    // const auto max_exp = runTime->getArg<size_t>("max-exp", "maxexp", 14);
    //
    // const auto sizes = metrics::pow2_sizes(min_exp, max_exp);
    //
    // const std::vector<size_t> column_counts =
    //     arg_columns ? std::vector<size_t>{arg_columns} : std::vector<size_t>{1, 2, 4, 8};
    //
    // for (const auto num_columns : column_counts) {
    //     const std::vector<size_t> sort_counts =
    //         arg_sort_columns ? std::vector<size_t>{arg_sort_columns}
    //                          : std::vector<size_t>{1, 2, 4, 8};
    //     for (const auto num_sort_columns : sort_counts) {
    //         if (num_sort_columns > num_columns) continue;
    //         run_config(num_columns, num_sort_columns, sizes);
    //     }
    // }

    return 0;
}
