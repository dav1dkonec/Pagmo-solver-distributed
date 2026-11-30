#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include "worker_info_repository.h"
#include <ranges>
#include <string>
#include <thread>
#include <chrono>

TEST_CASE("Worker Info Repository - join and leave", "[worker-info]") {
    worker_info_repository repo;
    
    SECTION("worker counts as connected once it reports its hardware") {
        repo.worker_joined("worker1");
        REQUIRE(repo.get_worker_count() == 0);
        
        repo.worker_reported_cores("worker1", 4);
        REQUIRE(repo.get_connected_workers().contains("worker1"));
    }
    
    SECTION("rejoining with a known record needs no new report") {
        repo.worker_joined("worker1");
        repo.worker_reported_cores("worker1", 4);
        repo.worker_left("worker1");
        
        repo.worker_joined("worker1");
        REQUIRE(repo.get_worker_count() == 1);
    }
    
    SECTION("worker leave removes from connected") {
        repo.worker_joined("worker1");
        repo.worker_reported_cores("worker1", 4);
        repo.worker_left("worker1");
        REQUIRE(repo.get_worker_count() == 0);
    }
    
    SECTION("multiple workers") {
        for (const auto* id : {"w1", "w2", "w3"}) {
            repo.worker_joined(id);
            repo.worker_reported_cores(id, 4);
        }
        
        REQUIRE(repo.get_worker_count() == 3);
        
        repo.worker_left("w2");
        REQUIRE(repo.get_worker_count() == 2);
    }
}

TEST_CASE("Worker Info Repository - work tracking", "[worker-info]") {
    worker_info_repository repo;
    
    SECTION("track single job") {
        repo.worker_joined("worker1");
        repo.worker_started_work("worker1");
        
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        repo.worker_finished_work("worker1", 50, "DE", 12, 1, 1);
        
        auto info = repo.get_worker_info("worker1");
        REQUIRE(info.has_value());
        REQUIRE(info->totalStats.processedPopulation == 50);
        REQUIRE(info->totalStats.workTime > 0);
        // The worker reported 12 ms of it as computation; the rest is transfer.
        REQUIRE(info->totalStats.evolveTime == 12);
        REQUIRE(info->totalStats.workTime >= info->totalStats.evolveTime);
    }
    
    SECTION("track multiple jobs") {
        repo.worker_joined("worker1");
        
        repo.worker_started_work("worker1");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        repo.worker_finished_work("worker1", 100, "DE", 5, 1, 1);
        
        repo.worker_started_work("worker1");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        repo.worker_finished_work("worker1", 200, "PSO", 7, 1, 1);
        
        auto info = repo.get_worker_info("worker1");
        REQUIRE(info->totalStats.processedPopulation == 300);
        REQUIRE(info->totalStats.evolveTime == 12);
    }
    
    SECTION("stats by algorithm") {
        repo.worker_joined("worker1");
        
        repo.worker_started_work("worker1");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        repo.worker_finished_work("worker1", 100, "DE", 4, 1, 1);
        
        repo.worker_started_work("worker1");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        repo.worker_finished_work("worker1", 150, "DE", 6, 1, 1);
        
        repo.worker_started_work("worker1");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        repo.worker_finished_work("worker1", 50, "PSO", 3, 1, 1);
        
        auto info = repo.get_worker_info("worker1");
        REQUIRE(info->statsByAlgorithm["DE"].processedPopulation == 250);
        REQUIRE(info->statsByAlgorithm["PSO"].processedPopulation == 50);
        REQUIRE(info->statsByAlgorithm["DE"].evolveTime == 10);
        REQUIRE(info->statsByAlgorithm["PSO"].evolveTime == 3);
    }
}

TEST_CASE("Worker Info Repository - work rate", "[worker-info]") {
    worker_info_repository repo;
    repo.worker_joined("worker1");

    SECTION("the rate is measured for the whole node") {
        repo.worker_started_work("worker1");
        repo.worker_finished_work("worker1", 800, "DE", 100, 4, 1);

        // 800 individuals in 100 ms is 8 individuals per ms, however many islands carried them
        REQUIRE(repo.get_worker_info("worker1")->totalStats.nodeWorkRate == 8.0);
    }

    SECTION("a later sample ages the average instead of replacing it") {
        repo.worker_started_work("worker1");
        repo.worker_finished_work("worker1", 100, "DE", 100, 1, 1);
        repo.worker_started_work("worker1");
        repo.worker_finished_work("worker1", 300, "DE", 100, 1, 1);

        const auto throughput = repo.get_worker_info("worker1")->totalStats.nodeWorkRate;
        REQUIRE(throughput > 1.0);
        REQUIRE(throughput < 3.0);
    }

    SECTION("core count is zero until the worker reports it") {
        REQUIRE(repo.get_worker_info("worker1")->coreCount == 0);

        repo.worker_reported_cores("worker1", 4);
        REQUIRE(repo.get_worker_info("worker1")->coreCount == 4);
    }

    SECTION("generations count towards the work, not just individuals") {
        repo.worker_started_work("worker1");
        repo.worker_finished_work("worker1", 800, "DE", 100, 4, 50);

        // The same unit at 50 generations is 50 times the computing
        REQUIRE(repo.get_worker_info("worker1")->totalStats.nodeWorkRate == 400.0);
    }

    SECTION("an unstated generation count leaves the rate at individuals per millisecond") {
        repo.worker_started_work("worker1");
        repo.worker_finished_work("worker1", 800, "DE", 100, 4, 0);

        REQUIRE(repo.get_worker_info("worker1")->totalStats.nodeWorkRate == 8.0);
    }

    SECTION("a plain join leaves the work rate record alone") {
        repo.worker_started_work("worker1");
        repo.worker_finished_work("worker1", 400, "DE", 100, 2, 1);

        repo.worker_joined("worker1");
        REQUIRE(repo.get_worker_info("worker1")->totalStats.nodeWorkRate == 4.0);
    }
}

TEST_CASE("Worker Info Repository - queries", "[worker-info]") {
    worker_info_repository repo;
    
    SECTION("get info for unknown worker") {
        auto info = repo.get_worker_info("unknown");
        REQUIRE(!info.has_value());
    }
    
    SECTION("get connected workers") {
        repo.worker_joined("w1");
        repo.worker_reported_cores("w1", 4);
        repo.worker_joined("w2");
        repo.worker_reported_cores("w2", 8);
        
        auto workers = repo.get_connected_workers();
        REQUIRE(workers.size() == 2);
        REQUIRE(workers.contains("w1"));
        REQUIRE(workers.contains("w2"));
    }
}

TEST_CASE("Worker Info Repository - error handling", "[worker-info]") {
    worker_info_repository repo;
    
    SECTION("start work on unknown throws") {
        REQUIRE_THROWS_AS(repo.worker_started_work("unknown"), std::runtime_error);
    }
    
    SECTION("finish work on unknown throws") {
        REQUIRE_THROWS_AS(
            repo.worker_finished_work("unknown", 100, "DE", 0, 1, 1),
            std::runtime_error
        );
    }
}

TEST_CASE("Worker Info Repository - wait until", "[worker-info]") {
    worker_info_repository repo;
    
    SECTION("wait_until_worker_count blocks until reached") {
        std::thread t([&repo]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            repo.worker_joined("worker1");
            repo.worker_reported_cores("worker1", 4);
        });
        
        auto start = std::chrono::high_resolution_clock::now();
        repo.wait_until_worker_count(1);
        auto end = std::chrono::high_resolution_clock::now();
        
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);
        REQUIRE(elapsed.count() >= 100);
        
        t.join();
    }
    
    SECTION("timed wait gives up when nobody connects") {
        auto start = std::chrono::high_resolution_clock::now();
        const bool reached = repo.wait_until_worker_count(1, std::chrono::milliseconds(50));
        auto end = std::chrono::high_resolution_clock::now();
        
        REQUIRE_FALSE(reached);
        REQUIRE(std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count() >= 50);
    }
    
    SECTION("timed wait returns immediately when target is already met") {
        repo.worker_joined("worker1");
        repo.worker_reported_cores("worker1", 4);
        
        REQUIRE(repo.wait_until_worker_count(1, std::chrono::milliseconds(5000)));
    }
}

TEST_CASE("Worker Info Repository - calibration", "[worker-info]") {
    worker_info_repository repo;
    repo.worker_joined("w1");
    const auto key = worker_info_repository::calibration_key("DE", "problem_a");

    SECTION("a unit is filed under solver and problem, with its run and whether it converged") {
        repo.start_run("problem_a");
        repo.worker_stopped("w1", "DE", 320, 105.5, false);
        repo.start_run("problem_a");
        repo.worker_stopped("w1", "DE", 160, 120.0, true);

        const auto samples = repo.get_worker_info("w1")->stopSamples.at(key);
        REQUIRE(samples.size() == 2);
        REQUIRE(samples[0].population == 320);
        REQUIRE(samples[0].generations == 105.5);
        REQUIRE(!samples[0].censored);
        REQUIRE(samples[1].censored);
        REQUIRE(samples[1].run == samples[0].run + 1);
    }

    SECTION("another problem or solver gets its own samples") {
        repo.start_run("problem_b");
        repo.worker_stopped("w1", "DE", 320, 50.0, false);
        repo.worker_stopped("w1", "PSO", 320, 60.0, false);

        const auto info = repo.get_worker_info("w1");
        REQUIRE(!info->stopSamples.contains(key));
        REQUIRE(info->stopSamples.size() == 2);
    }

    SECTION("nothing is filed without a problem fingerprint or for an unknown worker") {
        repo.worker_stopped("w1", "DE", 320, 50.0, false);
        repo.start_run("");
        repo.worker_stopped("w1", "DE", 320, 50.0, false);
        repo.start_run("problem_a");
        repo.worker_stopped("w2", "DE", 320, 50.0, false);

        REQUIRE(repo.get_worker_info("w1")->stopSamples.empty());
        REQUIRE(!repo.get_worker_info("w2").has_value());
    }

    SECTION("only the newest samples are kept") {
        repo.start_run("problem_a");
        for (int i = 0; i < 100; ++i) {
            repo.worker_stopped("w1", "DE", 320, static_cast<double>(i), false);
        }

        const auto samples = repo.get_worker_info("w1")->stopSamples.at(key);
        REQUIRE(samples.size() == 64);
        REQUIRE(samples.back().generations == 99.0);
    }
}

namespace
{
    stop_sample exact(const uint64_t population, const double generations)
    {
        return {population, generations, 1, false};
    }

    stop_sample censored(const uint64_t population, const double generations)
    {
        return {population, generations, 1, true};
    }
}

TEST_CASE("Worker Info Repository - generations from samples", "[worker-info]") {
    constexpr double WINDOW = 5;

    SECTION("no samples, no estimate") {
        REQUIRE(!fit_generations({}, WINDOW).has_value());
    }

    SECTION("converged samples give their median plus the window") {
        // The calibration measured on the Mac: no dependence on the population
        const std::vector<stop_sample> samples{exact(160, 104.3), exact(344, 98.9), exact(204, 120.1),
                                               exact(348, 112.6), exact(208, 113.4), exact(348, 112.3)};
        const auto estimate = fit_generations(samples, WINDOW);
        REQUIRE(std::string{estimate->basis} == "median");
        REQUIRE(estimate->model.slope == 0);
        REQUIRE(estimate->model.intercept == 112.3 + WINDOW);
    }

    SECTION("a censored sample counts as needing more, so the median does not drift down") {
        // Planned at 115: what converged stopped below, what did not needed more than 110
        const std::vector<stop_sample> samples{exact(320, 100), exact(320, 104), censored(320, 111),
                                               censored(320, 112), exact(320, 108)};
        const auto estimate = fit_generations(samples, WINDOW);
        REQUIRE(std::string{estimate->basis} == "median");
        REQUIRE(estimate->censored == 2);
        // Kaplan-Meier: 4/5 after 100, 3/5 after 104, 2/5 after 108
        REQUIRE(estimate->model.intercept == 108 + WINDOW);
    }

    SECTION("with fewer than half converged the generations grow") {
        const std::vector<stop_sample> samples{censored(320, 29), censored(320, 29.5), exact(320, 20)};
        const auto estimate = fit_generations(samples, WINDOW);
        REQUIRE(std::string{estimate->basis} == "growth");
        REQUIRE(estimate->model.intercept == Catch::Approx(1.5 * 29.5));
    }

    SECTION("a significant positive slope gives a line") {
        std::vector<stop_sample> samples;
        for (const uint64_t n : {100, 200, 300, 400}) {
            samples.push_back(exact(n, 50 + 0.1 * static_cast<double>(n) + 1));
            samples.push_back(exact(n, 50 + 0.1 * static_cast<double>(n) - 1));
        }
        const auto estimate = fit_generations(samples, WINDOW);
        REQUIRE(std::string{estimate->basis} == "regression");
        REQUIRE(estimate->model.slope == Catch::Approx(0.1));
        REQUIRE(estimate->model.intercept == Catch::Approx(50 + WINDOW));
    }

    SECTION("a slope within the noise or a negative one falls back to the median") {
        const std::vector<stop_sample> noisy{exact(100, 110), exact(100, 95), exact(400, 100), exact(400, 112)};
        REQUIRE(std::string{fit_generations(noisy, WINDOW)->basis} == "median");

        const std::vector<stop_sample> falling{exact(100, 120), exact(200, 110), exact(300, 100), exact(400, 90)};
        REQUIRE(std::string{fit_generations(falling, WINDOW)->basis} == "median");
    }

    SECTION("only the newest 16 samples count") {
        std::vector<stop_sample> samples(20, exact(320, 10));
        for (auto& sample : samples | std::views::drop(4)) {
            sample.generations = 100;
        }
        REQUIRE(fit_generations(samples, WINDOW)->model.intercept == 100 + WINDOW);
    }
}

TEST_CASE("Worker Info Repository - planning a node", "[worker-info]") {
    worker_info_repository repo;
    repo.worker_joined("w1");
    repo.worker_joined("w2");

    SECTION("nothing without a problem") {
        repo.start_run("");
        REQUIRE(!repo.estimate_generations("w1", "DE", 5).has_value());
    }

    SECTION("a node short of samples is planned from all nodes") {
        repo.start_run("problem_a");
        for (const double g : {100.0, 110.0, 120.0}) {
            repo.worker_stopped("w1", "DE", 320, g, false);
        }
        repo.worker_stopped("w2", "DE", 320, 60.0, false);

        REQUIRE(repo.estimate_generations("w1", "DE", 5)->model.intercept == 110 + 5);
        // Pooled: 60, 100, 110, 120
        REQUIRE(repo.estimate_generations("w2", "DE", 5)->model.intercept == 100 + 5);
        REQUIRE(!repo.estimate_generations("w2", "PSO", 5).has_value());
    }
}
