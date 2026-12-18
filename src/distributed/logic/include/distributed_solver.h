#pragma once
#include <chrono>
#include <functional>
#include <unordered_set>

#include "distributed_controller.h"
#include "fitness_order.h"
#include "pagmo/archipelago.hpp"

enum class load_balancing_strategy
{
    ALL_ISLANDS_EQUAL,
    BY_PERFORMANCE
};

/**
 * How a node too slow to keep the cluster's pace is held back. An island cannot go below its
 * minimum population, so the generation count is the only one of the two that can make a node's
 * unit cheaper than that floor.
 */
enum class heterogeneity_policy
{
    // Shares are sized so that every node runs the full generation count; a node that cannot fill
    // even its smallest island by the deadline is left out
    BY_POPULATION,
    // As above, but each node runs the generations its stopping points were calibrated to, and the
    // shares are balanced on those; the plan's generation count holds until there are samples
    BY_CONVERGENCE,
    // Every node gets the same share and the generation count alone is fitted to the deadline
    BY_GENERATIONS
};

/**
 * Builds the algorithm portfolio for a generation count. It has to return the same algorithms in
 * the same order whatever the count, because islands are matched to the portfolio by index.
 */
using algorithm_factory = std::function<std::vector<pagmo::algorithm>(size_t generationCount)>;

/**
 * One island's worth of the plan. The algorithm is named by its index rather than held, because
 * the island's generation count decides which instance of it the island gets.
 */
struct island_assignment
{
    size_t populationSize;
    size_t generationCount;
    std::string preferredWorkerId;
    size_t algorithmIndex;
};

class distributed_solver : public logger_control
{
    load_balancing_strategy _loadBalancingStrategy;

    heterogeneity_policy _heterogeneityPolicy;

    // Stopping point measured on the workers; a window of 0 turns it off
    double _stopEpsilon = 0.0;
    size_t _stopWindowGenerations = 0;
    // Identifies the problem for calibration; empty files none
    std::string _problemFingerprint{};
    // Longest cycle by_convergence may plan, by cutting generations; zero sets no limit
    std::chrono::milliseconds _cycleTimeLimit{};
    // Picks the result and the migrants; SmartCGMS's default rule when empty
    fitness_comparator _better{};
    // Algorithms that evolve no population, by name: local methods that start from one point
    std::unordered_set<std::string> _populationFree{};
    // Whether the shares are planned again after every cycle from the rates it measured
    bool _replanEachCycle = false;

    distributed_controller _controller;
    size_t _expectedWorkerCount;

    pagmo::archipelago _archipelago{};

    std::vector<pagmo::vector_double> _initialHints{};
    // The node each island was planned for, by island index, so the migration log can name them
    std::vector<std::string> _islandWorkers{};
    void _log_migration() const;
    void _set_island_hints(pagmo::island& isl) const;

    /**
     * Decides how the population is divided for this evolution cycle: one island per node that
     * can shorten the cycle, each sized so that the nodes finish at about the same time.
     * @param populationSize The total population size
     * @param generationCount Generations every share is evolved for
     * @param algorithmNames The portfolio, in the order islands are handed indices into it
     * @param minIslandPopSize Minimal population size for one island
     * @return One assignment per island the plan admits
     */
    std::vector<island_assignment> _generate_work_plan(size_t populationSize, size_t generationCount,
                                                       const std::vector<std::string>& algorithmNames,
                                                       size_t minIslandPopSize);

    /**
     * Resizes the islands to a plan made from the rates measured so far. An island whose share
     * shrank hands its worst individuals to those whose share grew, so the islands keep their own
     * populations otherwise. Generation counts and the set of islands stay as first planned.
     */
    void _rebalance_islands(size_t populationSize, size_t generationCount,
                            const std::vector<std::string>& algorithmNames, size_t minIslandPopSize);

public:
    /**
     * - Constructs the distributed solver and its internal components
     * - The distributed_controller's server is started immediately on another thread, as this object is constructed
     *  - This means that workers can connect as soon as this object is constructed
     * @param controllerAddress URL on which the distributed controller will run (e.g. "tcp://localhost:5555")
     * @param expectedWorkerCount the expected amount of workers, the current amount connected to controller will be used if not specified
     * @param loadBalancingStrategy determines how populations are calculated for each island
     * @param heterogeneityPolicy determines what a node too slow to keep the pace gives up
     */
    explicit distributed_solver(const std::string& controllerAddress, const size_t expectedWorkerCount = 1,
                                load_balancing_strategy loadBalancingStrategy =
                                    load_balancing_strategy::BY_PERFORMANCE,
                                heterogeneity_policy heterogeneityPolicy =
                                    heterogeneity_policy::BY_POPULATION);

    ~distributed_solver();;

    void evolve(const pagmo::problem& problem,
                const algorithm_factory& makeAlgorithms,
                size_t populationSize,
                size_t generationCount,
                size_t cycleCount = 1,
                size_t minIslandPopSize = 40
    );

    void set_initial_hints(const std::vector<pagmo::vector_double>& hints);

    pagmo::vector_double wait_until_completion();

    pagmo::vector_double get_best_individual();

    pagmo::evolve_status get_status() const;

    std::vector<pagmo::vector_double> get_best_N_individuals(size_t N);

    void wait_until_workers_connect(size_t workerCount);

    void wait_until_workers_connect();

    // Same, but gives up after timeout. Returns whether all expected workers connected.
    bool wait_until_workers_connect(size_t workerCount, std::chrono::milliseconds timeout);

    bool wait_until_workers_connect(std::chrono::milliseconds timeout);

    // A worker that drops off mid-unit keeps its unit this long before it goes to another node
    void set_worker_rejoin_timeout(std::chrono::milliseconds timeout);

    // Whether builds offered by workers for other platforms are catalogued and served
    void set_accept_peer_builds(bool accept);

    // Workers report when improvement fell below epsilon (relative) over windowGenerations generations
    void set_stopping_point(double epsilon, size_t windowGenerations);

    // Stopping points of the following evolve() calls are filed as calibration of this problem
    void set_problem_fingerprint(std::string fingerprint);

    // Plans the shares again after every cycle, at the cost of the islands waiting for each other
    void set_replan_each_cycle(bool replan);

    // by_convergence cuts every node's generations alike so that the cycle keeps to this
    void set_cycle_time_limit(std::chrono::milliseconds limit);

    // Decides which individuals are better, here in the controller; workers keep the default rule
    void set_comparator(fitness_comparator better);

    // Each node running one of these gets one individual to start from, and generations by its speed
    void set_population_free_algorithms(std::unordered_set<std::string> names);

    size_t get_current_worker_count();

    size_t get_expected_worker_count() const;

protected:
    std::string get_default_log_name() const override
    {
        return "./logs/solver";
    }
};
