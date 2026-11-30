#pragma once
#include <boost/archive/archive_exception.hpp>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <pagmo/s11n.hpp>
#include <boost/serialization/unordered_map.hpp>
#include <boost/serialization/vector.hpp>
#include <boost/serialization/version.hpp>
#include "logger_init.h"
#include "work_plan.h"

struct work_stats
{
    /**
     * Maximal uint64_t value is: 18446744073709551615.
     * We're using milliseconds, if we convert this value to years (divide by 3,154e+10),
     * the result is: 2149100000000000 years. Therefore it's safe to assume these variables
     * will never overflow.
    */

    // Total round-trip time measured by the controller: transfer + computation
    uint64_t workTime = 0;
    // Of which the worker reported as computation. workTime - evolveTime is the transfer cost.
    uint64_t evolveTime = 0;
    // Individuals the worker really evolved, as reported by the worker
    uint64_t processedPopulation = 0;

    // Individuals times generations per millisecond of computation on the whole node, aged so
    // that recent units dominate
    double nodeWorkRate = 0;
    uint64_t samples = 0;

    // Folds one finished unit into the cumulative totals and into the work rate average
    void add_sample(uint64_t workTimeMs, uint64_t evolveTimeMs, uint64_t population, uint64_t generationCount);

private:
    //####################################
    //# BOOST SERIALIZE
    //####################################

    friend class boost::serialization::access;

    template <typename Archive>
    void serialize(Archive& ar, const unsigned version)
    {
        if (version < 5)
        {
            // Earlier versions kept the rate of one island, which a node running one population
            // does not have. Neither that nor older rates can be converted.
            throw boost::archive::archive_exception(boost::archive::archive_exception::unsupported_class_version);
        }

        ar & BOOST_SERIALIZATION_NVP(workTime);
        ar & BOOST_SERIALIZATION_NVP(evolveTime);
        ar & BOOST_SERIALIZATION_NVP(processedPopulation);
        ar & BOOST_SERIALIZATION_NVP(nodeWorkRate);
        ar & BOOST_SERIALIZATION_NVP(samples);
    }
};

BOOST_CLASS_VERSION(work_stats, 5)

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

struct worker_info
{
    work_stats totalStats{};
    std::unordered_map<std::string, work_stats> statsByAlgorithm{};

    // Islands the worker can run in parallel, as it reported on connecting. Zero until it does.
    size_t coreCount{};

    // Calibration of the stopping point, by calibration_key(); the newest samples only
    std::unordered_map<std::string, std::vector<stop_sample>> stopSamples{};

    // Place to save a timestamp when worker_started_work() is called
    std::chrono::high_resolution_clock::time_point lastWorkStartTime;

private:
    //####################################
    //# BOOST SERIALIZE
    //####################################

    friend class boost::serialization::access;

    template <typename Archive>
    void serialize(Archive& ar, const unsigned version)
    {
        ar & BOOST_SERIALIZATION_NVP(totalStats);
        ar & BOOST_SERIALIZATION_NVP(statsByAlgorithm);

        if (version >= 1)
        {
            ar & BOOST_SERIALIZATION_NVP(coreCount);
        }
        if (version >= 2)
        {
            ar & BOOST_SERIALIZATION_NVP(stopSamples);
        }
    }
};

BOOST_CLASS_VERSION(worker_info, 2)

class worker_info_repository
{
    // Protect members of this class
    std::mutex _mtx{};

    // Notifying when the number of connected workers changes
    std::condition_variable _cv;

    std::unordered_set<std::string> _connectedWorkers;

    std::unordered_map<std::string, worker_info> _workerRecords;

    // Runs started so far, kept across sessions; the current one is _runCount
    uint64_t _runCount{};
    // Problem of the current run; empty files no calibration
    std::string _problemFingerprint{};

public:
    void worker_joined(const std::string& workerID, worker_info info = worker_info{});

    void worker_left(const std::string& workerID);

    void worker_started_work(const std::string& workerID);

    void worker_finished_work(const std::string& workerID, size_t processedPopulation, const std::string& algoName,
                              uint64_t evolveTimeMs, size_t islandCount, size_t generationCount);

    /**
     * Records what the worker itself knows about its hardware, see MsgType::WORKER_INFO. This is
     * also what admits it to the connected set, because a plan built without it would misjudge
     * the node; a worker reconnecting with a stored record is admitted by worker_joined().
     */
    void worker_reported_cores(const std::string& workerID, size_t coreCount);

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

    // Convergence belongs to a solver on a problem, so samples are kept under both
    static std::string calibration_key(const std::string& algoName, const std::string& problemFingerprint);

    // Drops every record, so that settings which could not be read are started over
    void clear();

    std::optional<worker_info> get_worker_info(const std::string& workerID);

    std::unordered_set<std::string> get_connected_workers();

    size_t get_worker_count();

    void wait_until_worker_count(size_t target);

    // Same, but gives up after timeout. Returns whether the target was reached.
    bool wait_until_worker_count(size_t target, std::chrono::milliseconds timeout);

private:
    //####################################
    //# BOOST SERIALIZE
    //####################################

    friend class boost::serialization::access;

    template <typename Archive>
    void serialize(Archive& ar, const unsigned version)
    {
        ar & BOOST_SERIALIZATION_NVP(_workerRecords);
        if (version >= 1)
        {
            ar & BOOST_SERIALIZATION_NVP(_runCount);
        }
    }
};

BOOST_CLASS_VERSION(worker_info_repository, 1)
