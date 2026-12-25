#include <nlohmann/json.hpp>

#include "core/paths.hpp"
#include "doctest.h"
#include "trackers/one_euro_filter.hpp"

using namespace etvr;

TEST_CASE("the filter gives Python's numbers, with steps of any length and with fixed steps") {
    const auto cases = nlohmann::json::parse(paths::read_file(ETVR_FIXTURES "/trackers/one_euro.json"));
    REQUIRE(cases.size() == 4);
    for (const auto& c : cases) {
        CAPTURE(c["name"].get<std::string>());
        OneEuroOptions options{0.5, 0.3, 1.2, std::nullopt};
        if (!c["step_s"].is_null()) options.step_s = c["step_s"].get<double>();
        OneEuroFilter filter({0.0, 0.5, -1.0}, options, 100.0);
        filter.min_cutoff()[1] = 0.0004;
        filter.beta()[1] = 0.9;
        filter.beta()[2] = 0.0;
        for (size_t i = 0; i < c["t"].size(); ++i) {
            CAPTURE(i);
            auto values = c["x"][i].get<std::vector<double>>();
            filter.filter(values, c["t"][i].get<double>());
            for (size_t k = 0; k < values.size(); ++k) CHECK(values[k] == doctest::Approx(c["y"][i][k].get<double>()).epsilon(1e-9));
        }
    }
}

TEST_CASE("a frame with another number of channels is refused") {
    OneEuroFilter filter({0.0, 0.0});
    std::vector<double> three(3);
    CHECK_THROWS_AS(filter.filter(three), std::invalid_argument);
}
