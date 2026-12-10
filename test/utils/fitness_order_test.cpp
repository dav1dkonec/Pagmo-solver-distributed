#include <catch2/catch_test_macros.hpp>
#include "fitness_order.h"

#include <limits>
#include <random>
#include <vector>

namespace
{
    const double missing = std::numeric_limits<double>::quiet_NaN();
    const double infinite = std::numeric_limits<double>::infinity();

    // Better only when it wins on every objective, so most pairs beat neither
    bool dominates(const fitness_view a, const fitness_view b)
    {
        for (size_t i = 0; i < a.size(); ++i)
        {
            if (!(a[i] < b[i]))
            {
                return false;
            }
        }
        return true;
    }
}

TEST_CASE("Fitness order - finiteness", "[fitness-order]")
{
    const double usable[]{1.0, -2.0};
    const double unusable[]{1.0, missing};
    const double unbounded[]{infinite};

    REQUIRE(all_finite(usable));
    REQUIRE_FALSE(all_finite(unusable));
    REQUIRE_FALSE(all_finite(unbounded));
}

TEST_CASE("Fitness order - default rule", "[fitness-order]")
{
    SECTION("one objective: the smaller wins") {
        const double a[]{1.0};
        const double b[]{2.0};
        REQUIRE(default_better(a, b));
        REQUIRE_FALSE(default_better(b, a));
    }

    SECTION("strict dominance decides before the norm") {
        // a wins on both objectives, although its norm is the larger one
        const double a[]{-3.0, -3.0};
        const double b[]{-1.0, -1.0};
        REQUIRE(default_better(a, b));
        REQUIRE_FALSE(default_better(b, a));
    }

    SECTION("without dominance the smaller norm wins") {
        const double a[]{1.0, 3.0};
        const double b[]{3.0, 2.0};
        REQUIRE(default_better(a, b));
        REQUIRE_FALSE(default_better(b, a));
    }

    SECTION("the same norm is decided by the first objective, one way only") {
        const double a[]{0.0, 1.0};
        const double b[]{1.0, 0.0};
        REQUIRE(default_better(a, b));
        REQUIRE_FALSE(default_better(b, a));
    }

    SECTION("equal fitness is not better") {
        const double a[]{1.0, 2.0};
        REQUIRE_FALSE(default_better(a, a));
    }

    SECTION("an unusable fitness loses") {
        const double a[]{missing, 0.0};
        const double b[]{5.0, 5.0};
        REQUIRE_FALSE(default_better(a, b));
        REQUIRE(default_better(b, a));
        REQUIRE_FALSE(default_better(a, a));
    }
}

TEST_CASE("Fitness order - ranking", "[fitness-order]")
{
    SECTION("one objective by value, NaN last") {
        const std::vector<std::vector<double>> f{{3.0}, {missing}, {1.0}, {2.0}};
        REQUIRE(rank_best(f, 1, 4) == std::vector<size_t>{2, 3, 0, 1});
        REQUIRE(rank_best(f, 1, 2) == std::vector<size_t>{2, 3});
    }

    SECTION("N above the count gives all") {
        const std::vector<std::vector<double>> f{{2.0}, {1.0}};
        REQUIRE(rank_best(f, 1, 10) == std::vector<size_t>{1, 0});
        REQUIRE(rank_best({}, 1, 3).empty());
    }

    SECTION("several objectives by the default rule") {
        // [1,1] dominates [2,2]; [2,2] beats [3,0.5] by norm; the NaN one loses to all
        const std::vector<std::vector<double>> f{{2.0, 2.0}, {1.0, 1.0}, {3.0, 0.5}, {missing, 0.0}};
        REQUIRE(rank_best(f, 2, 4) == std::vector<size_t>{1, 0, 2, 3});
    }

    SECTION("only the objectives are compared, not what follows them") {
        // A third value, e.g. a constraint, would reverse the order if it were counted
        const std::vector<std::vector<double>> f{{2.0, 2.0, -9.0}, {1.0, 1.0, 9.0}};
        REQUIRE(rank_best(f, 2, 2) == std::vector<size_t>{1, 0});
    }

    SECTION("a comparator that is not a strict weak order") {
        // The first three beat none of each other, so their norm orders them; [4,4] loses to all
        const std::vector<std::vector<double>> f{{1.0, 3.0}, {3.0, 1.0}, {2.0, 2.0}, {4.0, 4.0}};
        REQUIRE(rank_best(f, 2, 4, dominates) == std::vector<size_t>{2, 0, 1, 3});
    }

    SECTION("a comparator decides instead of the default rule") {
        const auto larger = [](const fitness_view a, const fitness_view b) { return a[0] > b[0]; };
        const std::vector<std::vector<double>> f{{1.0}, {3.0}, {2.0}};
        REQUIRE(rank_best(f, 1, 3, larger) == std::vector<size_t>{1, 2, 0});
    }

    SECTION("the comparator never sees an unusable fitness") {
        bool sawNonFinite = false;
        const auto watched = [&sawNonFinite](const fitness_view a, const fitness_view b)
        {
            sawNonFinite |= !all_finite(a) || !all_finite(b);
            return default_better(a, b);
        };
        const std::vector<std::vector<double>> f{{missing, 1.0}, {1.0, 1.0}, {2.0, 2.0}};
        REQUIRE(rank_best(f, 2, 3, watched) == std::vector<size_t>{1, 2, 0});
        REQUIRE_FALSE(sawNonFinite);
    }

    SECTION("the precomputed default rule ranks as comparing every pair does") {
        // Random fitnesses with negative values, ties and NaN, against default_better asked for each pair
        std::mt19937 rng{42};
        std::uniform_int_distribution<int> value{-3, 3};
        for (int round = 0; round < 20; ++round)
        {
            std::vector<std::vector<double>> f(30, std::vector<double>(3));
            for (auto& fitness : f)
            {
                for (auto& v : fitness)
                {
                    v = round % 4 == 0 && value(rng) == 3 ? missing : value(rng);
                }
            }

            std::vector<size_t> beaten(f.size(), 0);
            for (size_t a = 0; a < f.size(); ++a)
            {
                for (size_t b = 0; b < f.size(); ++b)
                {
                    beaten[b] += a != b && default_better(f[a], f[b]);
                }
            }
            const auto ranked = rank_best(f, 3, f.size());
            for (size_t i = 1; i < ranked.size(); ++i)
            {
                REQUIRE(beaten[ranked[i - 1]] <= beaten[ranked[i]]);
            }
        }
    }
}
