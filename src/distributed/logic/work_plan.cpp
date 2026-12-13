#include "work_plan.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
    // A node that has not shown what it can do is risked with no more than a minimum island per core:
    // enough to measure it on real work, and not so much that a wrong guess decides the cycle.
    size_t share_ceiling(const node_capability& node, const size_t minIslandPopSize)
    {
        return node.measured ? std::numeric_limits<size_t>::max() : node.coreCount * minIslandPopSize;
    }
}

double model_generations(const generation_model& model, const double share)
{
    if (model.slope == 0)
    {
        return model.intercept;
    }

    return model.intercept + model.slope * std::clamp(share, model.minPopulation, model.maxPopulation);
}

size_t planned_generations(const node_capability& node, const size_t share, const size_t generationCount)
{
    const auto& model = node.generations;
    if (model.intercept <= 0)
    {
        return generationCount;
    }

    return static_cast<size_t>(std::max(1.0, std::ceil(model_generations(model, static_cast<double>(share)))));
}

double predicted_time(const node_capability& node, const size_t share, const size_t generationCount)
{
    const double work = static_cast<double>(share) * static_cast<double>(std::max<size_t>(1, generationCount));

    return node.nodeWorkRate > 0 ? work / node.nodeWorkRate : 0;
}

size_t capacity_within(const node_capability& node, const double deadlineMs, const size_t generationCount,
                       const size_t minIslandPopSize)
{
    // The rate counts individuals times generations, so the work the deadline allows is divided by
    // the generations; within the calibrated populations those follow the line, N * (a + b * N) = work
    const double work = deadlineMs * node.nodeWorkRate;
    const auto& model = node.generations;
    double share = 0;
    if (model.intercept <= 0)
    {
        share = work / static_cast<double>(std::max<size_t>(1, generationCount));
    }
    else if (model.slope == 0)
    {
        share = work / model.intercept;
    }
    else if (const double low = model_generations(model, model.minPopulation); work <= model.minPopulation * low)
    {
        share = work / low;
    }
    else if (const double high = model_generations(model, model.maxPopulation); work >= model.maxPopulation * high)
    {
        share = work / high;
    }
    else
    {
        // The root within the range for either sign, as the fit keeps the work rising there
        share = (std::sqrt(model.intercept * model.intercept + 4 * model.slope * work) - model.intercept)
            / (2 * model.slope);
    }
    const auto reachable = static_cast<size_t>(share);

    return reachable < minIslandPopSize ? 0 : reachable;
}

size_t generations_within(const node_capability& node, const size_t share, const double deadlineMs)
{
    if (share == 0)
    {
        return 0;
    }

    // A share that fits exactly must not lose a generation to rounding in the division
    return static_cast<size_t>(deadlineMs * node.nodeWorkRate / static_cast<double>(share) * (1.0 + 1e-9));
}

std::vector<size_t> equal_shares(const std::vector<node_capability>& nodes, const size_t populationSize,
                                 const size_t minIslandPopSize)
{
    if (nodes.empty())
    {
        return {};
    }

    // The slowest nodes drop out first, because the leader is the one that carries the remainder
    const size_t admitted = std::max<size_t>(1, std::min(nodes.size(), populationSize / minIslandPopSize));
    const size_t base = populationSize / admitted;

    std::vector<size_t> shares(nodes.size(), 0);
    for (size_t i = 0; i < admitted; ++i)
    {
        shares.at(i) = base;
    }

    shares.front() += populationSize - base * admitted;

    return shares;
}

std::vector<size_t> balanced_shares(const std::vector<node_capability>& nodes, const size_t populationSize,
                                    const size_t generationCount, const size_t minIslandPopSize)
{
    if (nodes.empty())
    {
        return {};
    }

    // The leader can always take the whole population alone, so its time for that is the ceiling
    double feasible = predicted_time(nodes.front(), populationSize,
                                     planned_generations(nodes.front(), populationSize, generationCount)) + 1;
    double tooShort = 0;

    const auto fits = [&](const double deadline)
    {
        // The leader is not held to a ceiling, because it carries whatever the others cannot
        size_t total = capacity_within(nodes.front(), deadline, generationCount, minIslandPopSize);
        for (size_t i = 1; i < nodes.size(); ++i)
        {
            total += std::min(capacity_within(nodes.at(i), deadline, generationCount, minIslandPopSize),
                              share_ceiling(nodes.at(i), minIslandPopSize));
        }

        return total >= populationSize;
    };

    // 30 halvings narrow the deadline down to well under a second, finer than the shares need
    for (int i = 0; i < 30; ++i)
    {
        const double deadline = (tooShort + feasible) / 2;
        if (fits(deadline))
        {
            feasible = deadline;
        }
        else
        {
            tooShort = deadline;
        }
    }

    // The leader takes its own capacity first. Where the cluster has more capacity than the
    // population needs, the node served last gets nothing - that must not be the fastest one.
    std::vector<size_t> shares(nodes.size(), 0);
    shares.front() = std::min(capacity_within(nodes.front(), feasible, generationCount, minIslandPopSize),
                              populationSize);
    size_t unassigned = populationSize - shares.front();

    for (size_t i = 1; i < nodes.size() && unassigned > 0; ++i)
    {
        const size_t capacity = std::min(capacity_within(nodes.at(i), feasible, generationCount, minIslandPopSize),
                                         share_ceiling(nodes.at(i), minIslandPopSize));

        shares.at(i) = std::min(capacity, unassigned);
        unassigned -= shares.at(i);
    }

    // What the ceilings turned down goes back to the leader, the one node held to no ceiling
    shares.front() += unassigned;

    return shares;
}
