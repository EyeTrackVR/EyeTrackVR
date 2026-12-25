#include <atomic>
#include <vector>

#include "doctest.h"
#include "platform/os.hpp"
#include "vr/anticheat_guard.hpp"

using namespace etvr;

namespace {

// A Windows PC whose processes and clock the test sets; calls is what the layer was told
struct World {
    bool eac = false;
    double now = 1000.0;
    std::vector<bool> calls;
    LayerGuardDeps deps(bool supported = true) {
        LayerGuardDeps deps;
        deps.supported = supported;
        deps.eac_running = [this] { return eac; };
        deps.sync_layer = [this](bool on) { calls.push_back(on); };
        deps.clock = [this] { return now; };
        deps.watch = false;
        return deps;
    }
};
using Calls = std::vector<bool>;

}  // namespace

TEST_CASE("Easy Anti-Cheat is known by its process names") {
    for (const char* name : {"start_protected_game.exe", "EasyAntiCheat.exe", "EasyAntiCheat_EOS_Setup.exe", "EAC_Launcher.exe"}) {
        CHECK(is_eac_process(name));
    }
    for (const char* name : {"vrserver.exe", "EyeTrackApp.exe", "my_easyanticheat.exe", ""}) CHECK_FALSE(is_eac_process(name));
    if (!os::kIsWindows) CHECK_FALSE(eac_running());
}

TEST_CASE("the layer goes while Easy Anti-Cheat runs and comes back") {
    World world;
    LayerGuard guard(world.deps());
    guard.set_wanted(true);
    guard.poll();
    CHECK(world.calls == Calls{true});
    world.eac = true;
    guard.poll();
    guard.poll();
    CHECK(world.calls == Calls{true, false});
    CHECK(guard.blocked());
    // The launcher gone and the service not up yet: still off
    world.eac = false;
    world.now += kEacReleaseS - 1;
    guard.poll();
    CHECK(world.calls == Calls{true, false});
    world.now += 2;
    guard.poll();
    CHECK(world.calls == Calls{true, false, true});
    CHECK_FALSE(guard.blocked());
    guard.close();
    guard.close();
    CHECK(world.calls == Calls{true, false, true, false});
}

TEST_CASE("the layer is not installed into a running game, nor when it isn't wanted") {
    World world;
    world.eac = true;
    LayerGuard running(world.deps());
    running.set_wanted(true);
    CHECK(world.calls == Calls{false});

    World off;
    LayerGuard guard(off.deps());
    guard.set_wanted(false);
    off.eac = true;
    guard.poll();
    guard.close();
    CHECK(off.calls == Calls{false});
}

TEST_CASE("other systems keep the layer when the app closes") {
    World world;
    world.eac = true;
    LayerGuard guard(world.deps(false));
    guard.set_wanted(true);
    guard.close();
    CHECK(world.calls == Calls{true});
}

TEST_CASE("the guard watches by itself") {
    std::atomic<bool> eac{false}, layer_on{false};
    LayerGuardDeps deps;
    deps.supported = true;
    deps.eac_running = [&] { return eac.load(); };
    deps.sync_layer = [&](bool on) { layer_on = on; };
    LayerGuard guard(deps);
    guard.set_wanted(true);
    CHECK(layer_on);
    eac = true;
    for (const double end = now_s() + 5; layer_on && now_s() < end;) sleep_s(0.02);
    CHECK_FALSE(layer_on);
}
