#include <catch2/catch_test_macros.hpp>
#include "progress_measure.h"
#include "stop_tracker.h"

#include <cmath>
#include <limits>
#include <vector>

namespace
{
    const double missing = std::numeric_limits<double>::quiet_NaN();
}

TEST_CASE("Progress measure - one objective", "[progress-measure]")
{
    const progress_measure measure{1, {{4.0}, {missing}, {6.0}}};
    const double f = 3.0;

    REQUIRE(measure(&f) == 3.0);
    REQUIRE(measure.best_received() == 4.0);
}

TEST_CASE("Progress measure - several objectives", "[progress-measure]")
{
    SECTION("each objective counts in units of its best received value") {
        // Best values 0.5 and 2.0, from different individuals
        const progress_measure measure{2, {{0.5, 4.0}, {1.0, 2.0}, {2.0, 8.0}}};
        const double f[]{1.0, 4.0};
        REQUIRE(measure(f) == std::sqrt(8.0));
        REQUIRE(measure.best_received() == std::sqrt(5.0));
    }

    SECTION("an objective whose best is not positive keeps its own units") {
        const progress_measure measure{2, {{0.0, 2.0}, {-1.0, 4.0}}};
        const double f[]{3.0, 2.0};
        REQUIRE(measure(f) == std::sqrt(10.0));
    }

    SECTION("a non-finite objective gives NaN") {
        const progress_measure measure{2, {{1.0, 1.0}}};
        const double f[]{missing, 1.0};
        REQUIRE(std::isnan(measure(f)));
    }

    SECTION("nothing usable received starts from infinity") {
        const progress_measure measure{2, {{missing, 1.0}}};
        REQUIRE(std::isinf(measure.best_received()));
        REQUIRE(std::isinf(progress_measure(2, {}).best_received()));
    }
}

TEST_CASE("Progress measure - stopping point with objectives of different scale", "[progress-measure]")
{
    // The diagnosed case: the smaller objective improves by 3 %, the larger one not at all.
    // The raw norm moves by 0.2 %, below epsilon; the measured one by 1.6 %.
    const std::vector<double> hint{0.461, 1.948};
    stop_tracker tracker{progress_measure{2, {hint}}, 1, 0.005};
    const double candidate[]{0.4465, 1.948};
    tracker.record({1.0}, candidate);

    REQUIRE(tracker.result().stopEvaluation == 1);
}

TEST_CASE("Progress measure - infinite start with a zero epsilon", "[progress-measure]")
{
    // 0 * inf is NaN, so the first finite value must not depend on epsilon to count
    stop_tracker tracker{progress_measure{1, {}}, 1, 0.0};
    const double f = 3.0;
    tracker.record({1.0}, &f);

    REQUIRE(tracker.result().stopEvaluation == 1);
}
