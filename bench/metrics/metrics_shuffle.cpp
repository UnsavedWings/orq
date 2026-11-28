/**
 * @file metrics_shuffle.cpp
 * @brief Cost (rounds, total time, communication time) of shuffling a table, and of its two
 * building blocks, as a function of
 *  - the number of columns in the table,
 *  - the number of rows (column length).
 *
 * Measured, for every (number of columns, number of rows) pair:
 *  - `shuffle`        : the whole table shuffle, `operators::shuffle(_data_a, _data_b, size)`
 *                       (generate the permutation, apply it to every column).
 *  - `sharded_perm`   : `oblivious_apply_sharded_perm`, applied to the elementwise permutation
 *                       (done once per table shuffle, so independent of the column count).
 *  - `elementwise_perm`: `oblivious_apply_elementwise_perm`, applied to ALL columns of the table
 *                       (done once per column, so linear in the column count).
 *
 * The random sharded permutations and the elementwise permutation are produced outside of the
 * measured blocks for `sharded_perm` and `elementwise_perm`; `shuffle` includes everything.
 * Columns are binary shared (the cost does not depend on arithmetic vs. binary sharing).
 *
 * Optional arguments (otherwise a default sweep is used):
 *   --num-columns/-nc N   only this table width (default: 1, 2, 4, 8, 16)
 *   --min-exp/-minexp E   smallest table length is 2^E (default 5)
 *   --max-exp/-maxexp E   largest table length is 2^E (default 14)
 *
 * For rounds equal to the protocol's round complexity, run with a single worker and a single
 * batch (e.g. `-t 1 -b <large>`), see `util.h`.
 */
#include "orq.h"
#include "util.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

using Share = int32_t;

namespace {

/**
 * @brief `num_columns` binary-shared columns of random data. Built outside of the measured block.
 */
std::vector<BSharedVector<Share>> make_columns(const size_t num_columns, const size_t size) {
    std::vector<BSharedVector<Share>> columns;
    columns.reserve(num_columns);
    for (size_t c = 0; c < num_columns; ++c) {
        orq::Vector<Share> v(size);
        runTime->populateLocalRandom(v);
        columns.emplace_back(secret_share_b(v, 0));
    }
    return columns;
}

void run_config(const size_t num_columns, const std::vector<size_t>& sizes) {
    metrics::print_header("Table shuffle | " + std::string(metrics::share_name<Share>()) +
                          " | columns = " + std::to_string(num_columns));

    for (const auto size : sizes) {
        auto columns = make_columns(num_columns, size);

        std::vector<ASharedVector<Share>*> data_a;
        std::vector<BSharedVector<Share>*> data_b;
        data_b.reserve(columns.size());
        for (auto& c : columns) data_b.push_back(&c);

        const std::string suffix = " n=" + std::to_string(size);

        // Pre-generate the permutations (and let the parties exchange the PRG shares) outside of
        // the measured blocks, so that they are taken from the queue instead of being
        // generated on demand.
        //   shuffle:          1 sharded permutation + 1 pair per column
        //   sharded_perm:     1 sharded permutation
        //   elementwise_perm: 1 pair per column
        const auto pm = PermutationManager::get();
        pm->reserve(size, 2, 2 * num_columns);
        metrics::barrier();

        // 1. whole table shuffle (includes drawing the permutations from the queue)
        metrics::print_metrics("shuffle" + suffix,
                               [&] { orq::operators::shuffle(data_a, data_b, size); });

        // Inputs for the building blocks, generated outside of the measured blocks
        // (same construction as in `shuffle`).
        std::shared_ptr<ShardedPermutation> sharded_perm =
            pm->getNext<int32_t>(size, orq::Encoding::BShared);
        orq::ElementwisePermutation<decltype(columns[0].vector)> permutation(
            size, orq::Encoding::BShared);

        // 2. oblivious_apply_sharded_perm: once per table
        metrics::print_metrics("sharded_perm" + suffix, [&] {
            oblivious_apply_sharded_perm(permutation, sharded_perm);
        });

        // 3. oblivious_apply_elementwise_perm: once per column
        metrics::print_metrics("elementwise_perm" + suffix, [&] {
            for (auto& column : columns) {
                oblivious_apply_elementwise_perm(column, permutation);
            }
        });
    }
}

}  // namespace

int main(const int argc, char** argv) {
    orq_init(argc, argv);

    const auto sizes = metrics::pow2_sizes(5, 15);

    for (size_t column_count = 1; column_count < 16; ++column_count)
    {
        run_config(column_count, sizes);
    }

    return 0;
}
