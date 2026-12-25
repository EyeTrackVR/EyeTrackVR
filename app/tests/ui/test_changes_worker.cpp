#include <stdexcept>
#include <vector>

#include "core/clock.hpp"
#include "core/sync.hpp"
#include "doctest.h"
#include "ui/changes_worker.hpp"

using namespace etvr;

TEST_CASE("changes made while the worker is busy arrive together, the newest value of each") {
    std::vector<Json> seen;
    Event busy, go_on, done;
    ChangesWorker worker("test", [&](const Json& changes) {
        seen.push_back(changes);
        if (seen.size() == 1) {
            busy.set();
            go_on.wait_for(5);
            throw std::runtime_error("the next one still runs");
        }
        done.set();
    });
    worker.add({{"port", 1}});
    REQUIRE(busy.wait_for(5));
    const double begin = now_s();
    worker.add({{"port", 2}, {"on", true}});
    worker.add({{"port", 3}});
    CHECK(now_s() - begin < 1);  // it does not wait for the worker
    go_on.set();
    REQUIRE(done.wait_for(5));
    worker.stop();
    worker.add({{"port", 4}});
    CHECK(seen == std::vector<Json>{Json{{"port", 1}}, Json{{"port", 3}, {"on", true}}});
}
