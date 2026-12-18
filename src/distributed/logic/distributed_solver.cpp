#include "distributed_solver.h"

#include "logger_init.h"
#include "comparator_policies.h"
#include "distributed_island.h"
#include "number_utils.h"
#include "work_plan.h"
#include "population_tools.h"
#include "pagmo/bfe.hpp"
#include "pagmo/r_policies/fair_replace.hpp"
#include "pagmo/topologies/fully_connected.hpp"
#include "pagmo/utils/multi_objective.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <unordered_map>
#include <ranges>

void distributed_solver::_set_island_hints(pagmo::island& isl) const
{
    if (!_initialHints.empty())
    {
        auto pop = isl.get_population();
        const size_t popSize = pop.size();
        for (size_t i = 0; i < std::min(_initialHints.size(), popSize); i++)
        {
            pop.set_x(i, _initialHints.at(i));
        }
        isl.set_population(pop);
    }
}

namespace
{
    // Connected nodes by descending throughput, each already credited with the algorithm its
    // island will run.
    std::vector<node_capability> rank_nodes(worker_info_repository& repo,
                                            const std::vector<std::string>& algorithmNames,
                                            const std::unordered_set<std::string>& populationFree)
    {
        const auto connectedWorkers = repo.get_connected_workers();

        // A node that has not run anything yet is credited with what the measured ones average per
        // core, so its cores still count. With nothing measured at all the figure cancels out of
        // the ratios and the split is decided by core count alone.
        double measuredSum = 0;
        size_t measuredCount = 0;
        for (const auto& workerId : connectedWorkers)
        {
            const auto info = repo.get_worker_info(workerId);
            if (info && info->totalStats.samples > 0)
            {
                measuredSum += info->totalStats.nodeWorkRate / static_cast<double>(std::max<size_t>(1, info->coreCount));
                ++measuredCount;
            }
        }
        const double assumedCoreRate = measuredCount > 0 ? measuredSum / static_cast<double>(measuredCount) : 1.0;

        std::vector<node_capability> nodes;
        nodes.reserve(connectedWorkers.size());
        for (const auto& workerId : connectedWorkers)
        {
            const auto info = repo.get_worker_info(workerId);
            if (!info)
            {
                continue;
            }

            const size_t cores = std::max<size_t>(1, info->coreCount);
            const bool measured = info->totalStats.samples > 0;
            const double rate = measured ? info->totalStats.nodeWorkRate : assumedCoreRate * static_cast<double>(cores);

            nodes.push_back({workerId, cores, rate, measured});
        }

        std::ranges::sort(nodes, std::greater{}, &node_capability::nodeWorkRate);

        // Islands take their algorithm in order, so the fastest node runs the first one. Where a node
        // has already been measured on the algorithm it is about to run, that figure is the better one.
        for (size_t i = 0; i < nodes.size() && !algorithmNames.empty(); ++i)
        {
            // A worker that left since the ranking keeps its node rate; its unit goes to any free worker
            const auto info = repo.get_worker_info(nodes.at(i).workerId);
            if (!info)
            {
                continue;
            }
            const auto byAlgo = info->statsByAlgorithm.find(algorithmNames.at(i % algorithmNames.size()));

            if (byAlgo != info->statsByAlgorithm.end() && byAlgo->second.samples > 0)
            {
                nodes.at(i).nodeWorkRate = byAlgo->second.nodeWorkRate;
                nodes.at(i).measured = true;
            }
            else if (populationFree.contains(algorithmNames.at(i % algorithmNames.size())))
            {
                // Until measured, a run that evaluates one point at a time is taken for one core's share
                nodes.at(i).nodeWorkRate /= static_cast<double>(nodes.at(i).coreCount);
            }
        }

        return nodes;
    }
}

std::vector<island_assignment> distributed_solver::_generate_work_plan(
    const size_t populationSize, const size_t generationCount, const std::vector<std::string>& algorithmNames,
    const size_t minIslandPopSize)
{
    std::vector<island_assignment> output{};

    // Helper lambda - "round-robin" algorithm chooser
    size_t nextIndex = 0;
    auto chooseAlgorithm = [&]() -> size_t
    {
        if (nextIndex == algorithmNames.size())
            nextIndex = 0;

        const size_t chosen = nextIndex++;
        dist_logger()->debug("Choosing algorithm: {}", algorithmNames.at(chosen));
        return chosen;
    };

    auto nodes = rank_nodes(_controller.get_worker_info_repository(), algorithmNames, _populationFree);

    if (_heterogeneityPolicy == heterogeneity_policy::BY_CONVERGENCE && !algorithmNames.empty())
    {
        for (size_t i = 0; i < nodes.size(); ++i)
        {
            const auto estimate = _controller.get_calibration().estimate_generations(
                nodes.at(i).workerId, algorithmNames.at(i % algorithmNames.size()),
                static_cast<double>(_stopWindowGenerations));
            if (estimate)
            {
                nodes.at(i).generations = estimate->model;
            }
        }
    }

    // OPTION 1: no node to divide by, or the caller asked for an even split regardless of capability
    if (nodes.empty() || _loadBalancingStrategy == load_balancing_strategy::ALL_ISLANDS_EQUAL)
    {
        const size_t islandCount = std::max<size_t>(1, nodes.size());
        size_t islandPop = std::max(minIslandPopSize, populationSize / islandCount);
        // Make sure it's divisible by 4 (some algorithms require this)
        islandPop = ceil_to_multiple(islandPop, 4);

        for (size_t i = 0; i < islandCount; ++i)
        {
            // Empty worker id, it doesn't matter because all workers get the same amount of work
            output.push_back({
                .populationSize = islandPop, .generationCount = generationCount,
                .preferredWorkerId = "", .algorithmIndex = chooseAlgorithm()
            });
        }

        return output;
    }

    // Every node runs the algorithm of its rank, so the fastest node runs the first one
    const auto algorithm_of = [&](const size_t node) { return node % algorithmNames.size(); };
    // A solver without a population (a local method) starts from one point: its node gets one
    // individual, and as many generations as fit the time the others take, or the generation
    // count where only such solvers run
    const auto population_free = [&](const size_t node)
    {
        return _populationFree.contains(algorithmNames.at(algorithm_of(node)));
    };

    std::vector<node_capability> evolvingNodes;
    for (size_t i = 0; i < nodes.size(); ++i)
    {
        if (!population_free(i))
        {
            evolvingNodes.push_back(nodes.at(i));
        }
    }

    // OPTION 2: one island per node that the deadline leaves with work to do, sized so that they
    // all finish at about the same time
    std::vector<size_t> shares;
    double deadlineMs = 0;
    if (!evolvingNodes.empty())
    {
        shares = _heterogeneityPolicy == heterogeneity_policy::BY_GENERATIONS
                     ? equal_shares(evolvingNodes, populationSize, minIslandPopSize)
                     : balanced_shares(evolvingNodes, populationSize, generationCount, minIslandPopSize);

        // The fastest node carries the cycle even when the population is smaller than one island
        shares.front() = std::max(minIslandPopSize, shares.front());

        // The leader sets the pace by carrying its own share at its full generations, and the
        // others go as deep as that leaves them
        const size_t leaderPop = ceil_to_multiple(shares.front(), 4);
        deadlineMs = predicted_time(evolvingNodes.front(), leaderPop,
                                    planned_generations(evolvingNodes.front(), leaderPop, generationCount));
    }
    else
    {
        deadlineMs = predicted_time(nodes.front(), 1, planned_generations(nodes.front(), 1, generationCount));
    }

    // Only a node that is given a share it cannot finish in time may go less deep, so that the
    // other policies keep the full generation count exactly
    const bool fitDepth = _heterogeneityPolicy == heterogeneity_policy::BY_GENERATIONS;

    // The limit cuts every node by the same factor, which keeps them finishing together
    const double limitMs = static_cast<double>(_cycleTimeLimit.count());
    const double depthFactor = _heterogeneityPolicy == heterogeneity_policy::BY_CONVERGENCE && limitMs > 0
                                   && deadlineMs > limitMs
                                   ? limitMs / deadlineMs
                                   : 1.0;
    if (depthFactor < 1)
    {
        dist_logger()->info("Cycle of {:.0f} s cut to the limit of {:.0f} s", deadlineMs / 1000, limitMs / 1000);
    }

    size_t evolving = 0;
    size_t evolvingPopulation = 0;
    for (size_t i = 0; i < nodes.size(); ++i)
    {
        const auto& node = nodes.at(i);
        dist_logger()->debug("Choosing algorithm: {}", algorithmNames.at(algorithm_of(i)));

        if (population_free(i))
        {
            const size_t fitting = generations_within(node, 1, depthFactor * deadlineMs);
            const size_t generations = evolvingNodes.empty()
                                           ? std::min(planned_generations(node, 1, generationCount), fitting)
                                           : fitting;
            if (generations == 0)
            {
                dist_logger()->info("Leaving {} out of this cycle: it cannot finish a single generation in time",
                                    node.workerId);
                continue;
            }

            dist_logger()->debug("{} has been assigned 1 individual over {} generations, a solver without a "
                                 "population: {} cores at {:.5f} ind*gen/ms per run, predicted {:.0f} s",
                                 node.workerId, generations, node.coreCount, node.nodeWorkRate,
                                 predicted_time(node, 1, generations) / 1000);
            output.push_back({
                .populationSize = 1, .generationCount = generations,
                .preferredWorkerId = node.workerId, .algorithmIndex = algorithm_of(i)
            });
            continue;
        }

        const size_t share = shares.at(evolving);
        const bool leader = evolving == 0;
        ++evolving;

        if (share < minIslandPopSize)
        {
            dist_logger()->info("Leaving {} out of this cycle: {} cores at {:.5f} ind*gen/ms per node cannot "
                                "shorten it", node.workerId, node.coreCount, node.nodeWorkRate);
            continue;
        }

        // Make sure it's divisible by 4 (some algorithms require this)
        const size_t islandPop = ceil_to_multiple(share, 4);

        // The leader runs the full count by definition, since the deadline is its own time for it
        const size_t nodeGenerations = static_cast<size_t>(std::max(
            1.0, std::floor(depthFactor * static_cast<double>(planned_generations(node, islandPop, generationCount)))));
        const size_t islandGenerations = leader || !fitDepth
                                             ? nodeGenerations
                                             : std::min(generationCount, generations_within(node, islandPop, deadlineMs));
        if (islandGenerations == 0)
        {
            dist_logger()->info("Leaving {} out of this cycle: it cannot finish a single generation of {} "
                                "individuals in time", node.workerId, islandPop);
            continue;
        }

        dist_logger()->debug("{} has been assigned {} individuals over {} generations: {} cores at "
                             "{:.5f} ind*gen/ms per node, predicted {:.0f} s", node.workerId, islandPop,
                             islandGenerations, node.coreCount, node.nodeWorkRate,
                             predicted_time(node, islandPop, islandGenerations) / 1000);

        output.push_back({
            .populationSize = islandPop, .generationCount = islandGenerations,
            .preferredWorkerId = node.workerId, .algorithmIndex = algorithm_of(i)
        });
        evolvingPopulation += islandPop;
    }

    // A node left out takes its share with it, and rounding up to whole islands adds individuals
    if (!evolvingNodes.empty() && evolvingPopulation != populationSize)
    {
        dist_logger()->info("This cycle evolves {} of the {} requested individuals: {}", evolvingPopulation,
                            populationSize,
                            evolvingPopulation < populationSize
                                ? "the share of the nodes left out is not assigned"
                                : "shares are rounded up to multiples of 4 and to the minimum population");
    }

    return output;
}


distributed_solver::distributed_solver(const std::string& controllerAddress, const size_t expectedWorkerCount,
    const load_balancing_strategy loadBalancingStrategy, const heterogeneity_policy heterogeneityPolicy):
    _controller(controllerAddress), _expectedWorkerCount(expectedWorkerCount),
    _loadBalancingStrategy(loadBalancingStrategy), _heterogeneityPolicy(heterogeneityPolicy)
{
    _controller.run_server();
}

distributed_solver::~distributed_solver()
{
}

void distributed_solver::evolve(const pagmo::problem& problem, const algorithm_factory& makeAlgorithms,
                                const size_t populationSize, const size_t generationCount, const size_t cycleCount,
                                const size_t minIslandPopSize)
{
    // This will prevent interrupting the archipelago if it's already evolving
    if (_archipelago.status() == pagmo::evolve_status::busy ||
        _archipelago.status() == pagmo::evolve_status::busy_error)
    {
        throw std::runtime_error("Cannot start a new evolution while the previous one is still running.");
    }

    auto algorithms = makeAlgorithms(generationCount);
    if (algorithms.empty())
    {
        throw std::runtime_error("Cannot evolve, the algorithm factory returned an empty portfolio.");
    }

    // The stopping rule decides where a unit converges, so samples of another rule do not mix in
    _controller.get_calibration().start_run(
        _problemFingerprint.empty() || _stopWindowGenerations == 0
            ? std::string{}
            : std::format("{} eps {} w {}", _problemFingerprint, _stopEpsilon, _stopWindowGenerations));

    std::vector<std::string> algorithmNames;
    algorithmNames.reserve(algorithms.size());
    for (const auto& algorithm : algorithms)
    {
        algorithmNames.push_back(algorithm.get_name());
    }

    // A generation count is fixed when an algorithm is constructed, so islands that go to
    // different depths need portfolios of their own
    std::map<size_t, std::vector<pagmo::algorithm>> portfolios;
    portfolios.emplace(generationCount, std::move(algorithms));

    const auto portfolio_for = [&](const size_t generations) -> const std::vector<pagmo::algorithm>&
    {
        const auto known = portfolios.find(generations);
        if (known != portfolios.end())
        {
            return known->second;
        }

        auto built = makeAlgorithms(generations);
        if (built.size() != algorithmNames.size())
        {
            throw std::runtime_error("The algorithm factory returned a portfolio of a different size for "
                "another generation count.");
        }

        for (size_t i = 0; i < built.size(); ++i)
        {
            if (built.at(i).get_name() != algorithmNames.at(i))
            {
                throw std::runtime_error("The algorithm factory reordered the portfolio for another generation"
                    " count: expected " + algorithmNames.at(i) + ", got " + built.at(i).get_name());
            }
        }

        return portfolios.emplace(generations, std::move(built)).first->second;
    };

    // Archipelago using fully connected topology between the islands
    _archipelago = pagmo::archipelago{pagmo::fully_connected{}};
    _islandWorkers.clear();

    // One island per node the plan admits, each sized so that they all finish at about the same time
    const auto workPlan = _generate_work_plan(populationSize, generationCount, algorithmNames, minIslandPopSize);

    size_t startsGiven = 0;
    for (const auto& assignment : workPlan)
    {
        distributed_island dist_island{
            assignment.preferredWorkerId, assignment.generationCount, _stopEpsilon,
            _stopWindowGenerations
        };
        const auto& algorithm = portfolio_for(assignment.generationCount).at(assignment.algorithmIndex);

        // The initial population is evaluated on all of this machine's cores, by pagmo::bfe
        if (_populationFree.contains(algorithm.get_name()))
        {
            // A local method from the same point computes the same on every node, so each island
            // starts from a hint of its own and keeps its point instead of taking migrants
            auto isl = pagmo::island{
                dist_island, algorithm, problem, pagmo::bfe{}, assignment.populationSize, pagmo::fair_replace{0},
                comparator_select{_better}
            };
            if (startsGiven < _initialHints.size())
            {
                auto pop = isl.get_population();
                pop.set_x(0, _initialHints.at(startsGiven));
                isl.set_population(pop);
            }
            ++startsGiven;
            _archipelago.push_back(isl);
        }
        else
        {
            auto isl = pagmo::island{
                dist_island, algorithm, problem, pagmo::bfe{}, assignment.populationSize,
                comparator_replace{_better}, comparator_select{_better}
            };
            // We set the initial population to this island (hints) if there are any
            _set_island_hints(isl);
            _archipelago.push_back(isl);
        }
        _islandWorkers.push_back(assignment.preferredWorkerId);
    }

    // Start evolving; with replanning, every cycle but the last ends where all islands meet, so
    // that the next one is planned on the rates it measured. The last one runs on its own, as before.
    if (_replanEachCycle)
    {
        for (size_t cycle = 1; cycle < cycleCount; ++cycle)
        {
            _archipelago.evolve(1);
            _archipelago.wait_check();
            _rebalance_islands(populationSize, generationCount, algorithmNames, minIslandPopSize);
        }
        _archipelago.evolve(1);
    }
    else
    {
        _archipelago.evolve(cycleCount);
    }
    // Clear the hints so they're not re-used next time
    _initialHints.clear();
}

void distributed_solver::_rebalance_islands(const size_t populationSize, const size_t generationCount,
                                            const std::vector<std::string>& algorithmNames,
                                            const size_t minIslandPopSize)
{
    std::unordered_map<std::string, size_t> planned;
    for (const auto& assignment : _generate_work_plan(populationSize, generationCount, algorithmNames,
                                                      minIslandPopSize))
    {
        planned[assignment.preferredWorkerId] = assignment.populationSize;
    }

    // An island keeps its size where the plan has no share for its node: one without a population,
    // or a node the plan left out or lost; islands cannot be removed
    const size_t islandCount = _archipelago.size();
    std::vector<size_t> current(islandCount), target(islandCount);
    size_t surplus = 0, deficit = 0;
    for (size_t i = 0; i < islandCount; ++i)
    {
        current[i] = _archipelago[i].get_population().size();
        const auto share = i < _islandWorkers.size() ? planned.find(_islandWorkers[i]) : planned.end();
        target[i] = current[i] > 1 && share != planned.end() ? share->second : current[i];
        surplus += current[i] > target[i] ? current[i] - target[i] : 0;
        deficit += target[i] > current[i] ? target[i] - current[i] : 0;
    }

    // Only as many move as both sides allow, so the total population stays as it was
    size_t toGive = std::min(surplus, deficit);
    if (toGive == 0)
    {
        return;
    }

    std::vector<std::pair<pagmo::vector_double, pagmo::vector_double>> moving;
    for (size_t i = 0; i < islandCount && toGive > 0; ++i)
    {
        if (current[i] <= target[i])
        {
            continue;
        }

        const size_t give = std::min(current[i] - target[i], toGive);
        toGive -= give;

        auto pop = _archipelago[i].get_population();
        const auto ranked = get_best_N_individuals_indexes(pop.get_problem(), pop.get_f(), pop.size(), _better);
        pagmo::population kept{pop.get_problem(), 0u, pop.get_seed()};
        for (size_t r = 0; r < ranked.size(); ++r)
        {
            const auto idx = ranked[r];
            if (r < ranked.size() - give)
            {
                kept.push_back(pop.get_x()[idx], pop.get_f()[idx]);
            }
            else
            {
                moving.emplace_back(pop.get_x()[idx], pop.get_f()[idx]);
            }
        }
        _archipelago[i].set_population(kept);
    }

    for (size_t i = 0; i < islandCount && !moving.empty(); ++i)
    {
        if (target[i] <= current[i])
        {
            continue;
        }

        auto pop = _archipelago[i].get_population();
        for (size_t take = std::min(target[i] - current[i], moving.size()); take > 0; --take)
        {
            pop.push_back(moving.back().first, moving.back().second);
            moving.pop_back();
        }
        _archipelago[i].set_population(pop);
    }

    for (size_t i = 0; i < islandCount; ++i)
    {
        const size_t now = _archipelago[i].get_population().size();
        if (now != current[i])
        {
            dist_logger()->info("Replanned island {} ({}): {} -> {} individuals", i,
                                i < _islandWorkers.size() ? _islandWorkers[i] : std::string{"any worker"},
                                current[i], now);
        }
    }
}

void distributed_solver::set_replan_each_cycle(const bool replan)
{
    _replanEachCycle = replan;
}

void distributed_solver::set_cycle_time_limit(const std::chrono::milliseconds limit)
{
    _cycleTimeLimit = limit;
}

void distributed_solver::set_comparator(fitness_comparator better)
{
    _better = std::move(better);
}

void distributed_solver::set_population_free_algorithms(std::unordered_set<std::string> names)
{
    _controller.set_population_free_algorithms(names);
    _populationFree = std::move(names);
}

void distributed_solver::set_initial_hints(const std::vector<pagmo::vector_double>& hints)
{
    _initialHints = hints;
}

void distributed_solver::_log_migration() const
{
    // pagmo logs a migrant only once it has made it into the receiving population, as
    // (time, id, x, f, source island, destination island)
    const auto log = _archipelago.get_migration_log();
    std::map<std::pair<size_t, size_t>, size_t> byRoute;
    for (const auto& entry : log)
    {
        ++byRoute[{std::get<4>(entry), std::get<5>(entry)}];
    }

    const auto worker = [this](const size_t island)
    {
        return island < _islandWorkers.size() && !_islandWorkers[island].empty() ? _islandWorkers[island]
                                                                                  : std::string{"any worker"};
    };

    dist_logger()->info("Migration: {} migrants accepted between {} islands", log.size(), _archipelago.size());
    for (const auto& [route, count] : byRoute)
    {
        dist_logger()->info("Migration: {} from island {} ({}) into island {} ({})", count, route.first,
                            worker(route.first), route.second, worker(route.second));
    }
}

pagmo::vector_double distributed_solver::wait_until_completion()
{
    if (_archipelago.status() == pagmo::evolve_status::idle ||
        _archipelago.status() == pagmo::evolve_status::idle_error)
    {
        throw std::runtime_error("Cannot wait until completion, no evolution is running at the moment.");
    }

    _archipelago.wait_check();

    dist_logger()->info("Main Archipelago: Evolution finished");
    _log_migration();
    pagmo::vector_double bestIndividual = get_best_individual();

    std::string bestStr = "[";
    for (const double n : bestIndividual)
    {
        bestStr += std::to_string(n);
        bestStr += ", ";
    }
    bestStr += "]";
    dist_logger()->debug("Best individual: {}", bestStr);

    return bestIndividual;
}

pagmo::vector_double distributed_solver::get_best_individual()
{
    const auto best = get_best_N_individuals(1);
    return (!best.empty()) ? best.at(0) : pagmo::vector_double{};
}

pagmo::evolve_status distributed_solver::get_status() const
{
    return _archipelago.status();
}


std::vector<pagmo::vector_double> distributed_solver::get_best_N_individuals(const size_t N)
{
    if (_archipelago.size() == 0)
    {
        return {};
    }

    auto [allPopulations, allFitnesses] = merge_populations(_archipelago);
    auto bestIndividuals = select_best_N_individuals(
        _archipelago.begin()->get_population().get_problem(),
        allPopulations,
        allFitnesses,
        N,
        _better
    );

    return bestIndividuals;
}

void distributed_solver::wait_until_workers_connect(const size_t workerCount)
{
    _controller.get_worker_info_repository().wait_until_worker_count(workerCount);
}

void distributed_solver::wait_until_workers_connect()
{
    wait_until_workers_connect(_expectedWorkerCount);
}

bool distributed_solver::wait_until_workers_connect(const size_t workerCount,
                                                   const std::chrono::milliseconds timeout)
{
    return _controller.get_worker_info_repository().wait_until_worker_count(workerCount, timeout);
}

void distributed_solver::set_worker_rejoin_timeout(const std::chrono::milliseconds timeout)
{
    _controller.set_rejoin_timeout(timeout);
}

void distributed_solver::set_accept_peer_builds(const bool accept)
{
    _controller.set_accept_peer_builds(accept);
}

void distributed_solver::set_problem_fingerprint(std::string fingerprint)
{
    _problemFingerprint = std::move(fingerprint);
}

void distributed_solver::set_stopping_point(const double epsilon, const size_t windowGenerations)
{
    _stopEpsilon = epsilon;
    _stopWindowGenerations = windowGenerations;
}

bool distributed_solver::wait_until_workers_connect(const std::chrono::milliseconds timeout)
{
    return wait_until_workers_connect(_expectedWorkerCount, timeout);
}

size_t distributed_solver::get_current_worker_count()
{
    return _controller.get_worker_info_repository().get_worker_count();
}

size_t distributed_solver::get_expected_worker_count() const
{
    return _expectedWorkerCount;
}
