#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <vector>

// The objectives of one fitness
using fitness_view = std::span<const double>;

// True if fitness a is truly better than b; both hold the same objectives
using fitness_comparator = std::function<bool(fitness_view a, fitness_view b)>;

// False when any objective is NaN or infinite, as for a candidate that could not be evaluated
bool all_finite(fitness_view fitness);

/**
 * SmartCGMS's default rule (NFitness_Strategy::Master, Euclidean dominance), which its solvers use
 * without a comparator: a non-finite fitness loses, then strict dominance decides, then the smaller
 * norm, then the first objective that differs.
 */
bool default_better(fitness_view a, fitness_view b);

/**
 * Indexes of the N best fitnesses, best first. A comparator need not be a strict weak order (two
 * solutions on the Pareto front beat neither), so each fitness is ranked by how many others beat
 * it, then by its norm. A non-finite fitness loses before the comparator is asked.
 * @param fitness Fitness vectors; only their first objectiveCount values are compared
 * @param better Rule to rank by; default_better when empty
 */
std::vector<size_t> rank_best(const std::vector<std::vector<double>>& fitness, size_t objectiveCount, size_t N,
                              const fitness_comparator& better = {});
