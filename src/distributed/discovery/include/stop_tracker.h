#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "progress_measure.h"

// Outcome of one work unit: the last evaluation that still paid off.
struct stop_point
{
    size_t evaluations{};
    // Last e whose window improved by at least epsilon; 0 if none did
    size_t stopEvaluation{};
    uint64_t stopTimeMs{};
    // A full window without such improvement followed; the unit still ran all its generations
    bool converged{};
};

/**
 * Finds the evaluation after which a unit no longer pays off: the last e at which the best fitness
 * improved by at least epsilon (relative) over the last W evaluations, f(e - W) - f(e) >= eps*f(e - W).
 * f is the progress_measure of the best fitness so far, W is windowGenerations times the population
 * size, f(0) the best individual the unit received (+inf if none was usable) and f(e) = f(0) for e < 0.
 * Re-evaluating an individual the unit received is not search, so it is not counted at all.
 * Evaluations run in parallel, so record() is thread-safe.
 */
class stop_tracker
{
public:
    stop_tracker(progress_measure measure, size_t window, double epsilon,
                 const std::vector<std::vector<double>>& received = {});

    // fitness holds the objectives the measure was made for
    void record(const std::vector<double>& x, const double* fitness);
    stop_point result() const;

private:
    struct vector_hash
    {
        size_t operator()(const std::vector<double>& x) const noexcept;
    };

    // Read-only after construction, so lookups need no lock
    const std::unordered_set<std::vector<double>, vector_hash> _received;
    const progress_measure _measure;
    mutable std::mutex _guard{};
    const double _epsilon;
    const std::chrono::steady_clock::time_point _start{std::chrono::steady_clock::now()};
    // Best fitness after e evaluations, kept for the last W of them; slot e % W
    std::vector<double> _bestRing;
    double _best;
    size_t _evaluations{};
    size_t _lastSignificant{};
    uint64_t _lastSignificantMs{};
};
