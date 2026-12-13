#pragma once
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <pagmo/s11n.hpp>
#include <boost/serialization/unordered_map.hpp>
#include <boost/serialization/vector.hpp>
#include "work_plan.h"

// A unit's stopping point: its population and the generations to its last significant
// improvement, G * e* / e_total. Censored when the unit was still improving, so it needed more.
struct stop_sample
{
    uint64_t population{};
    double generations{};
    // Controller run it came from
    uint64_t run{};
    bool censored{};

private:
    friend class boost::serialization::access;

    template <typename Archive>
    void serialize(Archive& ar, unsigned)
    {
        ar & BOOST_SERIALIZATION_NVP(population);
        ar & BOOST_SERIALIZATION_NVP(generations);
        ar & BOOST_SERIALIZATION_NVP(run);
        ar & BOOST_SERIALIZATION_NVP(censored);
    }
};

// Generations a node is planned for, and what they were derived from
struct generation_estimate
{
    generation_model model{};
    // "regression", "median" or "growth"
    const char* basis{};
    size_t samples{};
    size_t censored{};
};

/**
 * Fits the newest samples: a line in the population where its slope is positive and significant,
 * otherwise the Kaplan-Meier median, which counts a censored sample as needing more than its value.
 * Where fewer than half converged, the most a unit was seen to need, raised by half.
 * @param samples Oldest first
 * @param windowGenerations Added to the fit, so that a unit stopping at it still converges
 */
std::optional<generation_estimate> fit_generations(const std::vector<stop_sample>& samples, double windowGenerations);

/**
 * Stopping points by node, solver and problem, kept across runs in a file of their own, apart from
 * the measured work rates: they describe how a solver converges, not what a node can do.
 */
class calibration_repository
{
    std::mutex _mtx{};

    // Newest samples by worker id, then by calibration_key()
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<stop_sample>>> _samples;

    // Runs started so far, kept across sessions; the current one is _runCount
    uint64_t _runCount{};
    // Problem of the current run; empty files no calibration
    std::string _problemFingerprint{};

public:
    // Begins a run; stopping points are filed under this problem and stopping rule
    void start_run(std::string problemFingerprint);

    // Files a unit's stopping point as a calibration sample of this node, solver and the run's problem
    void worker_stopped(const std::string& workerID, const std::string& algoName, size_t population,
                        double generations, bool censored);

    // Generations for this node and solver on the run's problem; the node's own samples where it
    // has enough of them, otherwise those of all nodes. Nothing without samples or a problem.
    std::optional<generation_estimate> estimate_generations(const std::string& workerID,
                                                            const std::string& algoName,
                                                            double windowGenerations);

    // Samples of a node under one key, oldest first
    std::vector<stop_sample> samples(const std::string& workerID, const std::string& key);

    // Convergence belongs to a solver on a problem, so samples are kept under both
    static std::string calibration_key(const std::string& algoName, const std::string& problemFingerprint);

    // Drops every sample, so that a file which could not be read is started over
    void initialize();

private:
    friend class boost::serialization::access;

    template <typename Archive>
    void serialize(Archive& ar, unsigned)
    {
        // The server thread files samples while the file is written
        std::scoped_lock lock(_mtx);
        ar & BOOST_SERIALIZATION_NVP(_samples);
        ar & BOOST_SERIALIZATION_NVP(_runCount);
    }
};
