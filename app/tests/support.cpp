#include "support.hpp"

#include "core/clock.hpp"

namespace etvr {

Json golden_json(const std::string& name) { return Json::parse(paths::read_file(paths::fs::path(ETVR_FIXTURES) / name)); }

bool wait_until(const std::function<bool()>& done, double seconds) {
    for (const double end = now_s() + seconds; now_s() < end; sleep_s(0.002))
        if (done()) return true;
    return done();
}

}  // namespace etvr
