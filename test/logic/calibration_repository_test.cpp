#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include "calibration_repository.h"
#include <ranges>
#include <string>

TEST_CASE("Calibration - filing samples", "[calibration]") {
    calibration_repository repo;
    const auto key = calibration_repository::calibration_key("DE", "problem_a");

    SECTION("a unit is filed under solver and problem, with its run and whether it converged") {
        repo.start_run("problem_a");
        repo.worker_stopped("w1", "DE", 320, 105.5, false);
        repo.start_run("problem_a");
        repo.worker_stopped("w1", "DE", 160, 120.0, true);

        const auto samples = repo.samples("w1", key);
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

        REQUIRE(repo.samples("w1", key).empty());
        REQUIRE(repo.samples("w1", calibration_repository::calibration_key("DE", "problem_b")).size() == 1);
        REQUIRE(repo.samples("w1", calibration_repository::calibration_key("PSO", "problem_b")).size() == 1);
    }

    SECTION("nothing is filed without a problem fingerprint") {
        repo.worker_stopped("w1", "DE", 320, 50.0, false);
        repo.start_run("");
        repo.worker_stopped("w1", "DE", 320, 50.0, false);

        REQUIRE(repo.samples("w1", calibration_repository::calibration_key("DE", "")).empty());
    }

    SECTION("only the newest samples are kept") {
        repo.start_run("problem_a");
        for (int i = 0; i < 100; ++i) {
            repo.worker_stopped("w1", "DE", 320, static_cast<double>(i), false);
        }

        const auto samples = repo.samples("w1", key);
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

TEST_CASE("Calibration - generations from samples", "[calibration]") {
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
        REQUIRE(estimate->model.minPopulation == 100);
        REQUIRE(estimate->model.maxPopulation == 400);
    }

    SECTION("a significant negative slope gives a line too") {
        const std::vector<stop_sample> falling{exact(100, 120), exact(200, 110), exact(300, 100), exact(400, 90)};
        const auto estimate = fit_generations(falling, WINDOW);
        REQUIRE(std::string{estimate->basis} == "regression");
        REQUIRE(estimate->model.slope == Catch::Approx(-0.1));
        REQUIRE(estimate->model.intercept == Catch::Approx(130 + WINDOW));
    }

    SECTION("a slope within the noise falls back to the median") {
        const std::vector<stop_sample> noisy{exact(100, 110), exact(100, 95), exact(400, 100), exact(400, 112)};
        REQUIRE(std::string{fit_generations(noisy, WINDOW)->basis} == "median");
    }

    SECTION("a line falling so steeply that a larger share is less work falls back to the median") {
        // 300 * 50 = 15000 individual generations, but 400 * 30 only 12000
        const std::vector<stop_sample> steep{exact(100, 90), exact(200, 70), exact(300, 50), exact(400, 30)};
        REQUIRE(std::string{fit_generations(steep, WINDOW)->basis} == "median");
    }

    SECTION("only the newest 16 samples count") {
        std::vector<stop_sample> samples(20, exact(320, 10));
        for (auto& sample : samples | std::views::drop(4)) {
            sample.generations = 100;
        }
        REQUIRE(fit_generations(samples, WINDOW)->model.intercept == 100 + WINDOW);
    }
}

TEST_CASE("Calibration - planning a node", "[calibration]") {
    calibration_repository repo;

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
