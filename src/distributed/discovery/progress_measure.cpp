#include "progress_measure.h"

#include <cmath>
#include <limits>

progress_measure::progress_measure(const size_t objectiveCount,
                                   const std::vector<std::vector<double>>& receivedFitness) :
    _scale(objectiveCount, 1.0),
    _bestReceived(std::numeric_limits<double>::infinity())
{
    if (objectiveCount > 1)
    {
        // Smallest finite value of each objective
        std::vector<double> best(objectiveCount, std::numeric_limits<double>::infinity());
        for (const auto& f : receivedFitness)
        {
            for (size_t i = 0; i < objectiveCount; ++i)
            {
                if (std::isfinite(f[i]) && f[i] < best[i])
                {
                    best[i] = f[i];
                }
            }
        }
        for (size_t i = 0; i < objectiveCount; ++i)
        {
            if (std::isfinite(best[i]) && best[i] > 0.0)
            {
                _scale[i] = best[i];
            }
        }
    }

    for (const auto& f : receivedFitness)
    {
        const double value = (*this)(f.data());
        if (value < _bestReceived)
        {
            _bestReceived = value;
        }
    }
}

double progress_measure::operator()(const double* fitness) const
{
    if (_scale.size() == 1)
    {
        return std::isfinite(fitness[0]) ? fitness[0] : std::numeric_limits<double>::quiet_NaN();
    }

    double sum = 0.0;
    for (size_t i = 0; i < _scale.size(); ++i)
    {
        if (!std::isfinite(fitness[i]))
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
        const double relative = fitness[i] / _scale[i];
        sum += relative * relative;
    }
    return std::sqrt(sum);
}

double progress_measure::best_received() const
{
    return _bestReceived;
}
