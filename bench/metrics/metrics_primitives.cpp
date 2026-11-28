/**
 * @file metrics_primitives.cpp
 * @brief Time, communication time and communication rounds of every
 * `BSharedVector` and `ASharedVector` operation, across share types and
 * vector sizes.
 *
 *
 * Build with `-DINSTRUMENT_THREADS=ON` to record communication time.
 */
#include "orq.h"
#include "util.h"

int main(const int argc, char** argv) {
    orq_init(argc, argv);

    auto size = runTime->getArg<size_t>("test-size", "r", 1 << 20);
    const auto sizes = metrics::pow2_sizes(10, size, 2);

    if constexpr (!metrics::COMM_TIME_AVAILABLE) {
        single_cout("note: built without INSTRUMENT_THREADS, communication time is not recorded");
    }

    metrics::run_bool_suite<int8_t, int16_t, int32_t, int64_t>(sizes);
    metrics::run_arith_suite<int8_t, int16_t, int32_t, int64_t>(sizes);

    return 0;
}
