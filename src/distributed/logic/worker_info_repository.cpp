#include "worker_info_repository.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

#include "number_utils.h"

namespace
{
    // Weight of the newest sample; the previous average halves after about two more units.
    constexpr double Throughput_Smoothing = 0.3;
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

    // Line through the converged samples, if they have a significant positive slope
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

        if (slope <= 0 || slope < T_Critical.at(std::min(n - 2, T_Critical.size() - 1)) * slopeError)
        {
            return std::nullopt;
        }
        return generation_model{intercept, slope};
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
        estimate.model = {line->intercept + windowGenerations, line->slope};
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

void work_stats::add_sample(const uint64_t workTimeMs, const uint64_t evolveTimeMs, const uint64_t population,
                            const uint64_t generationCount)
{
    workTime += workTimeMs;
    evolveTime += evolveTimeMs;
    processedPopulation += population;

    // An unstated generation count counts as one, which degrades the rate to individuals per
    // millisecond. Multiplied in last, so that a reported population cannot overflow the product.
    const double sample = safe_divide(population, evolveTimeMs)
        * static_cast<double>(std::max<uint64_t>(1, generationCount));

    // The first sample seeds the average instead of aging it
    nodeWorkRate = samples == 0 ? sample : Throughput_Smoothing * sample + (1 - Throughput_Smoothing) * nodeWorkRate;
    ++samples;
}

void worker_info_repository::worker_joined(const std::string& workerID, worker_info info)
{
    {
        std::scoped_lock lock(_mtx);
        dist_logger()->info("Worker joined - info collected");

        if (!_workerRecords.contains(workerID))
        {
            _workerRecords.insert({workerID, info});
        }

        // A node counts as connected once we know what it can do, so that a plan is never built
        // on a capability report still in flight. A record kept from an earlier session has it.
        if (_workerRecords.at(workerID).coreCount > 0)
        {
            _connectedWorkers.insert(workerID);
        }
    }
    _cv.notify_all();
}

void worker_info_repository::worker_left(const std::string& workerID)
{
    {
        std::scoped_lock lock(_mtx);
        dist_logger()->info("Worker left - info collected");

        _connectedWorkers.erase(workerID);
    }
    _cv.notify_all();
}

void worker_info_repository::worker_started_work(const std::string& workerID)
{
    std::scoped_lock lock(_mtx);
    dist_logger()->info("Worker started work - info collected");

    if (!_workerRecords.contains(workerID))
    {
        throw std::runtime_error(
            "Cannot perform worker_started_work(), worker " + workerID + " is not in _workerRecords.");
    }

    _workerRecords.at(workerID).lastWorkStartTime = std::chrono::high_resolution_clock::now();
}

void worker_info_repository::worker_reported_cores(const std::string& workerID, const size_t coreCount)
{
    {
        std::scoped_lock lock(_mtx);

        // The report can beat the join that creates the record, so make one if there is none yet
        _workerRecords[workerID].coreCount = coreCount;
        _connectedWorkers.insert(workerID);

        dist_logger()->info("Worker {} reports {} cores", workerID, coreCount);
    }
    _cv.notify_all();
}

void worker_info_repository::worker_finished_work(const std::string& workerID, const size_t processedPopulation,
                                                  const std::string& algoName, const uint64_t evolveTimeMs,
                                                  const size_t islandCount, const size_t generationCount)
{
    std::scoped_lock lock(_mtx);
    dist_logger()->info("Worker finished work - info collected");

    if (!_workerRecords.contains(workerID))
    {
        throw std::runtime_error(
            "Cannot perform worker_finished_work(), worker " + workerID + " is not in _workerRecords.");
    }

    auto& wInfo = _workerRecords.at(workerID);
    const auto startTime = wInfo.lastWorkStartTime;
    const auto endTime = std::chrono::high_resolution_clock::now();
    const auto workTime = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count();

    wInfo.totalStats.add_sample(workTime, evolveTimeMs, processedPopulation, generationCount);
    wInfo.statsByAlgorithm[algoName].add_sample(workTime, evolveTimeMs, processedPopulation, generationCount);

    dist_logger()->debug("{} round-trip {} ms, of which {} ms computing {} individuals over {} generations on {} "
                         "islands, work rate {:.5f} ind*gen/ms per node",
                         workerID, workTime, evolveTimeMs, processedPopulation, generationCount, islandCount,
                         wInfo.totalStats.nodeWorkRate);
}

void worker_info_repository::start_run(std::string problemFingerprint)
{
    std::scoped_lock lock(_mtx);
    ++_runCount;
    _problemFingerprint = std::move(problemFingerprint);
    dist_logger()->info("Run {} of problem {}", _runCount, _problemFingerprint.empty() ? "(none)" : _problemFingerprint);
}

void worker_info_repository::worker_stopped(const std::string& workerID, const std::string& algoName,
                                            const size_t population, const double generations, const bool censored)
{
    std::scoped_lock lock(_mtx);
    if (_problemFingerprint.empty() || !_workerRecords.contains(workerID))
    {
        return;
    }

    auto& samples = _workerRecords.at(workerID).stopSamples[calibration_key(algoName, _problemFingerprint)];
    if (samples.size() >= Max_Stop_Samples)
    {
        samples.erase(samples.begin());
    }
    samples.push_back({population, generations, _runCount, censored});

    dist_logger()->info("Calibration sample {} of {}: {} individuals {} {:.1f} generations, run {}",
                        samples.size(), workerID, population, censored ? "still improving after" : "converged in",
                        generations, _runCount);
}

std::optional<generation_estimate> worker_info_repository::estimate_generations(const std::string& workerID,
                                                                                const std::string& algoName,
                                                                                const double windowGenerations)
{
    std::scoped_lock lock(_mtx);
    if (_problemFingerprint.empty() || !_workerRecords.contains(workerID))
    {
        return std::nullopt;
    }

    const std::string key = calibration_key(algoName, _problemFingerprint);
    const auto& own = _workerRecords.at(workerID).stopSamples;
    const auto ownSamples = own.find(key);
    const bool fromOwn = ownSamples != own.end() && ownSamples->second.size() >= Min_Own_Samples;

    std::vector<stop_sample> samples;
    if (fromOwn)
    {
        samples = ownSamples->second;
    }
    else
    {
        // Nodes converge alike on one problem, so the others stand in, newest run last
        for (const auto& [id, info] : _workerRecords)
        {
            const auto found = info.stopSamples.find(key);
            if (found != info.stopSamples.end())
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

std::string worker_info_repository::calibration_key(const std::string& algoName,
                                                    const std::string& problemFingerprint)
{
    return algoName + " @ " + problemFingerprint;
}

void worker_info_repository::clear()
{
    {
        std::scoped_lock lock(_mtx);
        _connectedWorkers.clear();
        _workerRecords.clear();
    }
    _cv.notify_all();
}

std::optional<worker_info> worker_info_repository::get_worker_info(
    const std::string& workerID)
{
    std::scoped_lock lock(_mtx);
    dist_logger()->trace("Worker info requested");

    const auto record = _workerRecords.find(workerID);
    if (record != _workerRecords.end())
    {
        return record->second;
    }

    // Record for this id was not found
    return std::nullopt;
}

std::unordered_set<std::string> worker_info_repository::get_connected_workers()
{
    std::scoped_lock lock(_mtx);

    return _connectedWorkers;
}

size_t worker_info_repository::get_worker_count()
{
    std::scoped_lock lock(_mtx);

    return _connectedWorkers.size();
}

void worker_info_repository::wait_until_worker_count(const size_t target)
{
    std::unique_lock lock(_mtx);
    dist_logger()->info("Waiting until {} workers connect...", target);

    _cv.wait(lock, [&]
    {
        return _connectedWorkers.size() >= target;
    });
}

bool worker_info_repository::wait_until_worker_count(const size_t target, const std::chrono::milliseconds timeout)
{
    std::unique_lock lock(_mtx);
    dist_logger()->info("Waiting up to {} ms until {} workers connect...", timeout.count(), target);

    return _cv.wait_for(lock, timeout, [&]
    {
        return _connectedWorkers.size() >= target;
    });
}
