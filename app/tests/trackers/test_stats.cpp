#include <cmath>
#include <vector>

#include "doctest.h"
#include "trackers/stats.hpp"

using namespace etvr;

TEST_CASE("percentile equals numpy's") {
    const std::vector<double> values{7.5, -2, 3.25, 11, 0.5, 3.25};
    CHECK(percentile(values, 0) == -2);
    CHECK(percentile(values, 2) == doctest::Approx(-1.75).epsilon(1e-12));
    CHECK(percentile(values, 90) == doctest::Approx(9.25).epsilon(1e-12));
    CHECK(percentile(values, 100) == 11);
    CHECK(percentile({4}, 99) == 4);
    CHECK(std::isnan(percentile({1, std::nan(""), 2}, 50)));
}
