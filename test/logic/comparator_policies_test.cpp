#include <catch2/catch_test_macros.hpp>
#include "comparator_policies.h"
#include "population_tools.h"

#include <algorithm>
#include <vector>

#include <pagmo/algorithms/null_algorithm.hpp>
#include <pagmo/archipelago.hpp>
#include <pagmo/islands/thread_island.hpp>
#include <pagmo/problems/zdt.hpp>
#include <pagmo/topologies/fully_connected.hpp>

namespace
{
    // Individual i has decision vector {i} and the given fitness
    pagmo::individuals_group_t group(const std::vector<pagmo::vector_double>& fitness)
    {
        pagmo::individuals_group_t g;
        for (size_t i = 0; i < fitness.size(); ++i)
        {
            std::get<0>(g).push_back(i);
            std::get<1>(g).push_back({static_cast<double>(i)});
            std::get<2>(g).push_back(fitness[i]);
        }
        return g;
    }

    bool holds(const pagmo::individuals_group_t& g, const pagmo::vector_double& fitness)
    {
        return std::ranges::find(std::get<2>(g), fitness) != std::get<2>(g).end();
    }

    // The opposite of the default rule: a larger first objective is better
    bool larger_first(const fitness_view a, const fitness_view b)
    {
        return a[0] > b[0];
    }

    // ZDT1 with two variables: the first objective is x[0]
    pagmo::population zdt_population(const std::vector<double>& firstObjectives)
    {
        pagmo::population pop{pagmo::problem{pagmo::zdt{1u, 2u}}};
        for (const double f0 : firstObjectives)
        {
            pop.push_back({f0, 0.5});
        }
        return pop;
    }
}

TEST_CASE("Comparator policies - selection", "[comparator-policies]")
{
    const auto inds = group({{2.0, 2.0}, {1.0, 1.0}, {3.0, 3.0}});

    SECTION("the default rule picks the dominating individual") {
        const auto picked = comparator_select{}.select(inds, 1, 0, 2, 0, 0, {});
        REQUIRE(std::get<2>(picked) == std::vector<pagmo::vector_double>{{1.0, 1.0}});
    }

    SECTION("a comparator decides instead") {
        const auto picked = comparator_select{larger_first}.select(inds, 1, 0, 2, 0, 0, {});
        REQUIRE(std::get<2>(picked) == std::vector<pagmo::vector_double>{{3.0, 3.0}});
    }
}

TEST_CASE("Comparator policies - replacement", "[comparator-policies]")
{
    const auto inds = group({{2.0, 2.0}, {1.0, 1.0}, {3.0, 3.0}});

    SECTION("the best migrant takes the worst place") {
        const auto out = comparator_replace{}.replace(inds, 1, 0, 2, 0, 0, {}, group({{9.0, 9.0}, {0.5, 0.5}}));
        REQUIRE(std::get<2>(out).size() == 3);
        REQUIRE(holds(out, {0.5, 0.5}));
        REQUIRE_FALSE(holds(out, {3.0, 3.0}));
        REQUIRE_FALSE(holds(out, {9.0, 9.0}));
    }

    SECTION("a worse migrant is turned away") {
        const auto out = comparator_replace{}.replace(inds, 1, 0, 2, 0, 0, {}, group({{9.0, 9.0}}));
        REQUIRE(std::get<2>(out).size() == 3);
        REQUIRE_FALSE(holds(out, {9.0, 9.0}));
    }

    SECTION("a comparator decides instead") {
        const auto out = comparator_replace{larger_first}.replace(inds, 1, 0, 2, 0, 0, {},
                                                                  group({{0.5, 0.5}, {9.0, 9.0}}));
        REQUIRE(holds(out, {9.0, 9.0}));
        REQUIRE_FALSE(holds(out, {1.0, 1.0}));
    }
}

TEST_CASE("Comparator policies - migration between islands", "[comparator-policies]")
{
    // Two islands that do nothing but migrate, by a comparator that prefers a larger first objective
    pagmo::archipelago archi{pagmo::fully_connected{}};
    for (const auto& firstObjectives : {std::vector<double>{0.2, 0.3, 0.4}, std::vector<double>{0.1, 0.9, 0.5}})
    {
        archi.push_back(pagmo::island{pagmo::thread_island{}, pagmo::null_algorithm{},
                                      zdt_population(firstObjectives), comparator_replace{larger_first},
                                      comparator_select{larger_first}});
    }

    // One after the other, so that island 0 imports what island 1 has just offered
    archi[1].evolve();
    archi[1].wait_check();
    archi[0].evolve();
    archi[0].wait_check();

    const auto migrated = archi[0].get_population().get_x();
    REQUIRE(std::ranges::any_of(migrated, [](const auto& x) { return x[0] == 0.9; }));
    REQUIRE_FALSE(std::ranges::any_of(migrated, [](const auto& x) { return x[0] == 0.2; }));
}

TEST_CASE("Population Tools - several objectives", "[pop-tools]")
{
    const auto pop = zdt_population({0.3, 0.1, 0.7});
    const auto& prob = pop.get_problem();

    SECTION("the default rule ranks the result") {
        // ZDT1 at x[1] = 0.5: f = (0.1, 4.76), (0.3, 4.22), (0.7, 3.54); none dominates, the norm decides
        const auto best = select_best_N_individuals(prob, pop.get_x(), pop.get_f(), 3);
        REQUIRE(best[0][0] == 0.7);
        REQUIRE(best[1][0] == 0.3);
        REQUIRE(best[2][0] == 0.1);
    }

    SECTION("a comparator picks the result") {
        const auto smaller_first = [](const fitness_view a, const fitness_view b) { return a[0] < b[0]; };
        const auto best = select_best_N_individuals(prob, pop.get_x(), pop.get_f(), 1, smaller_first);
        REQUIRE(best.front()[0] == 0.1);
    }
}
