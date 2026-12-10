#include "fitness_order.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace
{
    double squared_norm(const fitness_view fitness)
    {
        return std::transform_reduce(fitness.begin(), fitness.end(), 0.0, std::plus<>{},
                                     [](const double f) { return f * f; });
    }

    // The default rule for two finite fitnesses with their squared norms: +1 when a is better,
    // -1 when b is, 0 when they are equal. One pass decides both directions.
    int default_order(const fitness_view a, const fitness_view b, const double aNorm, const double bNorm)
    {
        size_t aWins = 0;
        size_t bWins = 0;
        for (size_t i = 0; i < a.size(); ++i)
        {
            aWins += a[i] < b[i];
            bWins += b[i] < a[i];
        }
        if (aWins == 0 && bWins == 0)
        {
            return 0;
        }
        // One dominates the other
        if (aWins == 0 || bWins == 0)
        {
            return bWins == 0 ? 1 : -1;
        }
        if (aNorm != bNorm)
        {
            return aNorm < bNorm ? 1 : -1;
        }
        // Same distance on different coordinates, e.g. [0, 1] and [1, 0]: the first objective has priority
        const auto [aIt, bIt] = std::mismatch(a.begin(), a.end(), b.begin());
        return *aIt < *bIt ? 1 : -1;
    }
}

bool all_finite(const fitness_view fitness)
{
    return std::all_of(fitness.begin(), fitness.end(), [](const double f) { return std::isfinite(f); });
}

bool default_better(const fitness_view a, const fitness_view b)
{
    if (!all_finite(a))
    {
        return false;
    }
    if (!all_finite(b))
    {
        return true;
    }
    return default_order(a, b, squared_norm(a), squared_norm(b)) > 0;
}

std::vector<size_t> rank_best(const std::vector<std::vector<double>>& fitness, const size_t objectiveCount,
                              const size_t N, const fitness_comparator& better)
{
    const size_t count = fitness.size();
    const size_t ranked = std::min(N, count);

    // Computed once per fitness instead of in every comparison. The key orders ties: the value
    // itself for one objective, the squared norm otherwise, and last for a non-finite fitness.
    std::vector<fitness_view> views;
    std::vector<bool> finite(count);
    std::vector<double> norms(count);
    std::vector<double> keys(count);
    views.reserve(count);
    for (size_t i = 0; i < count; ++i)
    {
        views.emplace_back(fitness[i].data(), objectiveCount);
        finite[i] = all_finite(views[i]);
        norms[i] = squared_norm(views[i]);
        keys[i] = !finite[i] ? std::numeric_limits<double>::infinity()
                  : objectiveCount == 1 ? views[i][0]
                  : norms[i];
    }

    std::vector<size_t> idx(count);
    std::iota(idx.begin(), idx.end(), size_t{0});

    // One objective under the default rule is plain ordering by value
    if (!better && objectiveCount == 1)
    {
        std::partial_sort(idx.begin(), idx.begin() + static_cast<std::ptrdiff_t>(ranked), idx.end(),
                          [&keys](const size_t a, const size_t b) { return keys[a] < keys[b]; });
        idx.resize(ranked);
        return idx;
    }

    std::vector<size_t> beaten(count, 0);
    for (size_t a = 0; a < count; ++a)
    {
        for (size_t b = a + 1; b < count; ++b)
        {
            if (!finite[a] || !finite[b])
            {
                // A usable fitness beats an unusable one; two unusable ones beat neither
                if (finite[a] != finite[b])
                {
                    ++beaten[finite[a] ? b : a];
                }
                continue;
            }

            if (better)
            {
                beaten[b] += better(views[a], views[b]);
                beaten[a] += better(views[b], views[a]);
            }
            else
            {
                const int order = default_order(views[a], views[b], norms[a], norms[b]);
                beaten[a] += order < 0;
                beaten[b] += order > 0;
            }
        }
    }

    std::partial_sort(idx.begin(), idx.begin() + static_cast<std::ptrdiff_t>(ranked), idx.end(),
                      [&](const size_t a, const size_t b)
                      {
                          if (beaten[a] != beaten[b])
                          {
                              return beaten[a] < beaten[b];
                          }
                          if (keys[a] != keys[b])
                          {
                              return keys[a] < keys[b];
                          }
                          return a < b;
                      });
    idx.resize(ranked);
    return idx;
}
