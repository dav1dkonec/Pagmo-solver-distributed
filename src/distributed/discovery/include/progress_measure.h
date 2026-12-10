#pragma once
#include <cstddef>
#include <vector>

/**
 * Turns a fitness into one number for measuring progress: the Euclidean norm of the objectives, each
 * divided by its best value among the individuals a unit received, so that every objective counts
 * by its relative change and a large one cannot hide the others. One objective is taken as it is.
 */
class progress_measure
{
    std::vector<double> _scale;
    double _bestReceived;

public:
    // An objective whose best received value is not positive keeps its own units
    progress_measure(size_t objectiveCount, const std::vector<std::vector<double>>& receivedFitness);

    // NaN when any objective is not finite
    double operator()(const double* fitness) const;

    // The best received individual's value; +inf when none was usable
    double best_received() const;
};
