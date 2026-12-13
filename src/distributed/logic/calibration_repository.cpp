#include "calibration_repository.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

#include "logger_init.h"

namespace
{
    // Samples kept per node and key; older ones would hardly count once aged anyway
    constexpr size_t Max_Stop_Samples = 64;
    // Newest samples a plan is fitted to: the median of 16 is within ~3 generations at the
    // measured spread of ±9, and a change of problem behaviour shows within a few runs
    constexpr size_t Fit_Samples = 16;
    // A node with fewer samples of its own is planned from those of all nodes
    constexpr size_t Min_Own_Samples = 3;
    // A unit seen still improving gets this many times what it ran for
    constexpr double Growth_Factor = 1.5;
    // Two-sided 95 % Student t by degrees of freedom, up to Fit_Samples - 2
    constexpr std::array<double, 15> T_Critical{
        0, 12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36, 2.31, 2.26, 2.23, 2.20, 2.18, 2.16, 2.14};

    // Line through the converged samples, if they have a significant slope of either sign
    std::optional<generation_model> significant_line(const std::vector<stop_sample>& exact)
    {
        std::set<uint64_t> populations;
        for (const auto& sample : exact)
        {
            populations.insert(sample.population);
        }
        const size_t n = exact.size();
        if (n < 4 || populations.size() < 2)
        {
            return std::nullopt;
        }

        double meanN = 0, meanG = 0;
        for (const auto& sample : exact)
        {
            meanN += static_cast<double>(sample.population) / static_cast<double>(n);
            meanG += sample.generations / static_cast<double>(n);
        }
        double sxx = 0, sxy = 0;
        for (const auto& sample : exact)
        {
            const double dx = static_cast<double>(sample.population) - meanN;
            sxx += dx * dx;
            sxy += dx * (sample.generations - meanG);
        }
        const double slope = sxy / sxx;
        const double intercept = meanG - slope * meanN;

        double residuals = 0;
        for (const auto& sample : exact)
        {
            const double r = sample.generations - intercept - slope * static_cast<double>(sample.population);
            residuals += r * r;
        }
        const double slopeError = std::sqrt(residuals / static_cast<double>(n - 2) / sxx);

        if (std::abs(slope) < T_Critical.at(std::min(n - 2, T_Critical.size() - 1)) * slopeError)
        {
            return std::nullopt;
        }

        // A falling line is kept only while a larger share is still more work, N * (a + b * N) rising
        const auto [minPopulation, maxPopulation] = std::ranges::minmax(populations);
        if (intercept + 2 * slope * static_cast<double>(maxPopulation) <= 0)
        {
            return std::nullopt;
        }
        return generation_model{intercept, slope, static_cast<double>(minPopulation), static_cast<double>(maxPopulation)};
    }
}

std::optional<generation_estimate> fit_generations(const std::vector<stop_sample>& samples,
                                                   const double windowGenerations)
{
    if (samples.empty())
    {
        return std::nullopt;
    }

    std::vector<stop_sample> newest(samples.end() - static_cast<std::ptrdiff_t>(std::min(samples.size(), Fit_Samples)),
                                    samples.end());
    std::vector<stop_sample> exact;
    for (const auto& sample : newest)
    {
        if (!sample.censored)
        {
            exact.push_back(sample);
        }
    }
    generation_estimate estimate{{}, "", newest.size(), newest.size() - exact.size()};

    // A line from converged samples alone; the margin keeps a unit at the line converging
    if (const auto line = significant_line(exact))
    {
        estimate.model = *line;
        estimate.model.intercept += windowGenerations;
        estimate.basis = "regression";
        return estimate;
    }

    // Kaplan-Meier: at equal value a converged sample goes first, a censored one needed more
    std::ranges::sort(newest, [](const stop_sample& a, const stop_sample& b)
    {
        return a.generations != b.generations ? a.generations < b.generations : !a.censored && b.censored;
    });
    double survival = 1;
    size_t atRisk = newest.size();
    for (const auto& sample : newest)
    {
        if (!sample.censored)
        {
            survival *= 1 - 1.0 / static_cast<double>(atRisk);
            if (survival <= 0.5)
            {
                estimate.model = {sample.generations + windowGenerations, 0};
                estimate.basis = "median";
                return estimate;
            }
        }
        --atRisk;
    }

    // Fewer than half converged, so the median lies beyond what any unit ran for
    estimate.model = {Growth_Factor * newest.back().generations, 0};
    estimate.basis = "growth";
    return estimate;
}

void calibration_repository::start_run(std::string problemFingerprint)
{
    std::scoped_lock lock(_mtx);
    ++_runCount;
    _problemFingerprint = std::move(problemFingerprint);
    dist_logger()->info("Run {} of problem {}", _runCount, _problemFingerprint.empty() ? "(none)" : _problemFingerprint);
}

void calibration_repository::worker_stopped(const std::string& workerID, const std::string& algoName,
                                            const size_t population, const double generations, const bool censored)
{
    std::scoped_lock lock(_mtx);
    if (_problemFingerprint.empty())
    {
        return;
    }

    auto& samples = _samples[workerID][calibration_key(algoName, _problemFingerprint)];
    if (samples.size() >= Max_Stop_Samples)
    {
        samples.erase(samples.begin());
    }
    samples.push_back({population, generations, _runCount, censored});

    dist_logger()->info("Calibration sample {} of {}: {} individuals {} {:.1f} generations, run {}",
                        samples.size(), workerID, population, censored ? "still improving after" : "converged in",
                        generations, _runCount);
}

std::optional<generation_estimate> calibration_repository::estimate_generations(const std::string& workerID,
                                                                                const std::string& algoName,
                                                                                const double windowGenerations)
{
    std::scoped_lock lock(_mtx);
    if (_problemFingerprint.empty())
    {
        return std::nullopt;
    }

    const std::string key = calibration_key(algoName, _problemFingerprint);
    std::vector<stop_sample> samples;
    if (const auto node = _samples.find(workerID); node != _samples.end())
    {
        if (const auto own = node->second.find(key); own != node->second.end())
        {
            samples = own->second;
        }
    }
    const bool fromOwn = samples.size() >= Min_Own_Samples;

    if (!fromOwn)
    {
        // Nodes converge alike on one problem, so the others stand in, newest run last
        samples.clear();
        for (const auto& [id, byKey] : _samples)
        {
            if (const auto found = byKey.find(key); found != byKey.end())
            {
                samples.insert(samples.end(), found->second.begin(), found->second.end());
            }
        }
        std::ranges::stable_sort(samples, {}, &stop_sample::run);
    }

    auto estimate = fit_generations(samples, windowGenerations);
    if (estimate)
    {
        dist_logger()->info("Generations for {} by {} of {} {} samples ({} still improving): {:.1f} + {:.4f} * N",
                            workerID, estimate->basis, estimate->samples, fromOwn ? "own" : "pooled",
                            estimate->censored, estimate->model.intercept, estimate->model.slope);
    }
    return estimate;
}

std::vector<stop_sample> calibration_repository::samples(const std::string& workerID, const std::string& key)
{
    std::scoped_lock lock(_mtx);
    const auto node = _samples.find(workerID);
    if (node == _samples.end())
    {
        return {};
    }
    const auto found = node->second.find(key);
    return found == node->second.end() ? std::vector<stop_sample>{} : found->second;
}

std::string calibration_repository::calibration_key(const std::string& algoName,
                                                    const std::string& problemFingerprint)
{
    return algoName + " @ " + problemFingerprint;
}

void calibration_repository::initialize()
{
    std::scoped_lock lock(_mtx);
    _samples.clear();
    _runCount = 0;
}
