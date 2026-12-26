#include <variant>

#include "doctest.h"
#include "ui/page_test.hpp"
#include "ui/shot.hpp"
#include "ui/settings_advanced_page.hpp"
#include "ui/settings_outputs.hpp"

using namespace etvr;
using test::Shot;
using test::widget_rect;

namespace {

struct Vrcft {
    test::TempConfig temp;
    test::FakeNavigator navigator;
    OscQueue queue{kOscQueueSize};
    TrackingController tracking{temp.config, queue};
    DfrController dfr{temp.config};
    SettingsAdvancedPage page{{temp.config, navigator}, tracking, queue, dfr};
    Shot shot{{.width = 900, .height = 760}};
    Shot::Build build = [this](cui_ctx* ctx) { page.frame(ctx); };

    explicit Vrcft(settings::OutputMode mode = settings::OutputMode::VrcftV2) {
        settings::set_output_mode(temp.config, mode);
        page.open(SettingsAdvancedPage::Group::Connection);
        shot.frames(build, 3);
    }
    void type(const char* field, const char* text) {
        shot.click(widget_rect(shot.ctx(), {}, field), build);
        cui_input_key(shot.ctx(), CUI_KEY_A, true, CUI_MOD_PRIMARY);
        shot.frames(build);
        cui_input_key(shot.ctx(), CUI_KEY_A, false, 0);
        cui_input_key(shot.ctx(), CUI_KEY_NONE, false, 0);  // only this lets go of the modifier
        shot.type(text);
        shot.frames(build, 2);
    }
    std::vector<std::string> sent() {
        std::vector<std::string> fields;
        while (auto message = queue.try_pop()) fields.push_back(std::get<VrcftModuleMessage>(*message).field);
        return fields;
    }
};

}  // namespace

TEST_CASE("Connection sends only valid module edits to VRCFaceTracking") {
    Vrcft t;
    CHECK(widget_rect(t.shot.ctx(), {}, "gui_osc_port").w == 0);
    CHECK(widget_rect(t.shot.ctx(), {}, "gui_osc_recenter_address").w == 0);
    CHECK(widget_rect(t.shot.ctx(), {}, "gui_osc_recalibrate_address").w == 0);
    CHECK(widget_rect(t.shot.ctx(), {}, "gui_OutputMultiplier").w == 0);
    t.type("gui_osc_receiver_port", "9101");
    t.type("gui_VRCFTModulePort", "9100");
    t.type("gui_VRCFTModuleIPAddress", "127.0.0");
    t.shot.click(widget_rect(t.shot.ctx(), {}, "###gui_ShouldEmulateEyeWiden", test::kCheckboxId), t.build);
    t.shot.frames(t.build);
    t.shot.keep("vrcft");
    CHECK(t.sent().empty());  // nothing before it is saved
    t.page.on_hide();
    CHECK(t.sent() == std::vector<std::string>{"gui_ShouldEmulateEyeWiden", "gui_VRCFTModulePort"});
    CHECK(t.temp.saved().gui_VRCFTModulePort == 9100);
    CHECK(t.temp.saved().gui_osc_receiver_port == 9101);
    CHECK(t.temp.saved().gui_ShouldEmulateEyeWiden);
    CHECK(t.temp.saved().gui_VRCFTModuleIPAddress == "127.0.0.1");
}

TEST_CASE("module fields are hidden on every other output") {
    for (const auto mode : {settings::OutputMode::VrcftV1, settings::OutputMode::Native, settings::OutputMode::PyVrcft}) {
        Vrcft t(mode);
        CHECK(widget_rect(t.shot.ctx(), {}, "gui_VRCFTModulePort").w == 0);
        CHECK(widget_rect(t.shot.ctx(), {}, "###gui_ShouldEmulateEyeSquint", test::kCheckboxId).w == 0);
        t.type("gui_osc_receiver_port", "9200");
        t.page.on_hide();
        CHECK(t.sent().empty());
        CHECK(t.temp.saved().gui_osc_receiver_port == 9200);
    }
}
