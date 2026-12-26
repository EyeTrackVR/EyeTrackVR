#include <fstream>

#include <nlohmann/json.hpp>

#include "doctest.h"
#include "osc/vrcft_app.hpp"
#include "osc/vrcft_module_messenger.hpp"
#include "osc_test_util.hpp"

using namespace etvr;
using namespace std::string_literals;

TEST_CASE("VRCFaceTracking's output is offered only while both apps send") {
    osc_test::TestConfig test;
    test.set([](Settings& s) { s = Settings{}; });
    std::string asked;
    const vrcft_app::ProcessCheck runs = [&](std::string_view name) { return asked = name, true; };
    CHECK(vrcft_app::should_offer(test.store.get()->settings, runs));
    CHECK(asked == "VRCFaceTracking");
    CHECK_FALSE(vrcft_app::should_offer(test.store.get()->settings, [](std::string_view) { return false; }));
    test.store.update({{"gui_vrcft_offer", false}});  // answered No
    CHECK_FALSE(vrcft_app::should_offer(test.store.get()->settings, runs));
    test.store.update({{"gui_vrcft_offer", true}});
    test.store.update(vrcft_app::output_settings());  // answered Yes
    CHECK_FALSE(vrcft_app::should_offer(test.store.get()->settings, runs));
    CHECK(test.store.get()->settings.gui_osc_vrcft_v2);
    CHECK(test.store.get()->settings.gui_use_module);
    CHECK_FALSE(vrcft_app::process_running("etvr-no-such-process"));
}

TEST_CASE("the ETVR module is missing only from a module folder that is there") {
    const private_files::TempDir app_data("etvr-appdata-");
    CHECK_FALSE(vrcft_app::module_missing({}));
    CHECK_FALSE(vrcft_app::module_missing(app_data.path()));
    const auto libs = app_data.path() / "VRCFaceTracking" / "CustomLibs";
    std::filesystem::create_directories(libs / "360b014b");
    std::ofstream(libs / "360b014b" / "VRCFaceTracking.Baballonia.dll") << "";
    CHECK(vrcft_app::module_missing(app_data.path()));
    std::ofstream(libs / "360b014b" / vrcft_app::kModuleDll) << "";
    CHECK_FALSE(vrcft_app::module_missing(app_data.path()));
    std::filesystem::rename(libs / "360b014b" / vrcft_app::kModuleDll, libs / vrcft_app::kModuleDll);
    CHECK_FALSE(vrcft_app::module_missing(app_data.path()));
}

TEST_CASE("module settings become set commands with the type of the setting") {
    OscQueue queue(kOscQueueSize);
    queue_module_settings(queue, {{"gui_OutputMultiplier", 1}, {"gui_ShouldEmulateEyeWiden", true}, {"gui_VRCFTModuleIPAddress", "127.0.0.1"},
                                  {"gui_VRCFTModulePort", 8889}, {"gui_WidenThresholdV1_max", 0.75}, {"gui_LEAP", true},
                                  {"gui_ShouldEmulateEyeSquint", false}, {"gui_ShouldEmulateEyebrows", true}});
    osc_test::RecordingClient client;
    while (const auto message = queue.try_pop()) send_module_message(std::get<VrcftModuleMessage>(*message), client);
    CHECK(client.sent == std::vector<osc_test::Sent>{
                             {"/command/set/gui_ShouldEmulateEyeSquint/", {false}},
                             {"/command/set/gui_ShouldEmulateEyeWiden/", {true}},
                             {"/command/set/gui_ShouldEmulateEyebrows/", {true}},
                             {"/command/set/gui_VRCFTModuleIPAddress/", {"127.0.0.1"s}},
                             {"/command/set/gui_VRCFTModulePort/", {int32_t{8889}}},
                         });
    // A command needs a name, a field and a value
    const osc_test::LogCapture log;
    client.sent.clear();
    send_module_message({"set", "threshold", std::nullopt}, client);
    send_module_message({"", "threshold", OscArg(1.0)}, client);
    send_module_message({"set", "", OscArg(1.0)}, client);
    CHECK(client.sent.empty());
    CHECK(log.has("Misconfiguration"));
}
