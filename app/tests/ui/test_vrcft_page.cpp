#include <variant>

#include "doctest.h"
#include "ui/page_test.hpp"
#include "ui/shot.hpp"
#include "ui/vrcft_page.hpp"

using namespace etvr;
using test::Shot;
using test::widget_rect;

namespace {

struct Vrcft {
    test::TempConfig temp{"vrcft"};
    test::FakeNavigator navigator;
    OscQueue queue{kOscQueueSize};
    VrcftPage page{{temp.config, navigator}, queue, [](const auto&) {}};
    Shot shot{{.width = 900, .height = 760}};
    Shot::Build build = [this](cui_ctx* ctx) { page.frame(ctx); };

    Vrcft() {
        temp.config.edit([](Config& c) { c.settings.gui_osc_vrcft_v2 = true; });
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

TEST_CASE("the VRCFT page saves valid edits and tells the module") {
    Vrcft t;
    t.type("gui_VRCFTModulePort", "9100");
    t.type("gui_VRCFTModuleIPAddress", "127.0.0");
    t.shot.click(widget_rect(t.shot.ctx(), {"gui_WidenThresholdV1_min", "more"}, CUI_ICON_PLUS), t.build);
    t.shot.frames(t.build);
    t.shot.keep("vrcft");
    CHECK(t.sent().empty());  // nothing before it is saved
    t.page.on_hide();
    CHECK(t.sent() == std::vector<std::string>{"gui_VRCFTModulePort", "gui_WidenThresholdV1_min"});
    CHECK(t.temp.saved().gui_VRCFTModulePort == 9100);
    CHECK(t.temp.saved().gui_WidenThresholdV1_min == 0.61);
    CHECK(t.temp.saved().gui_VRCFTModuleIPAddress == "127.0.0.1");
}

TEST_CASE("the VRCFT page is only there for its output") {
    Vrcft t;
    CHECK(t.page.style().in_navigation);
    CHECK(t.navigator.page.empty());
    t.temp.config.edit([](Config& c) { c.settings.gui_osc_vrcft_v2 = false; });
    t.shot.frames(t.build);
    CHECK_FALSE(t.page.style().in_navigation);
    CHECK(t.navigator.page == "settings");
}
