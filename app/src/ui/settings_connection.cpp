#include "ui/settings_advanced_page.hpp"

#include <algorithm>
#include <regex>
#include <stdexcept>

#include "ui/settings_outputs.hpp"

namespace etvr {
namespace {

// Host name, IPv4 or IPv6 literal
Json parse_host(const std::string& typed) {
    static const std::regex host(R"(\s*([A-Za-z0-9._:-]{1,253})\s*)");
    std::smatch match;
    if (!std::regex_match(typed, match, host)) throw std::invalid_argument("OSC address must be a host name or IP address");
    return match[1].str();
}

}  // namespace

void SettingsAdvancedPage::connection(cui_ctx* ctx) {
    const auto mode = settings::output_mode(form_);
    const bool module = mode == settings::OutputMode::VrcftV2;
    const bool direct = mode == settings::OutputMode::PyVrcft;
    const bool babble = direct && form_.get<bool>("gui_babble");
    const bool sends = direct || !form_.get<bool>("gui_use_module");
    const float address_width = std::max(116.0f, settings::widest(ctx, {tr("preferences.module_address"), tr("preferences.osc_address"),
                                                                       tr("osc_advanced.babble_port")}));
    const float port_width = std::max(94.0f, settings::widest(ctx, {tr("preferences.module_port"), tr("osc_advanced.receiver_port"),
                                                                   tr("preferences.osc_port")}));
    const auto port = [&](const char* key, const char* label, float width) {
        ui::text(ctx, tr(label), {.width = CUI_PX(width)});
        form_.entry(ctx, key, settings::parse_port, {.width = CUI_PX(84)});
    };
    if (module) {
        {
            const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
            ui::text(ctx, tr("preferences.module_address"), {.width = CUI_PX(address_width)});
            form_.entry(ctx, "gui_VRCFTModuleIPAddress", settings::parse_ipv4);
            port("gui_VRCFTModulePort", "preferences.module_port", port_width);
        }
        {
            const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = settings::short_window(ctx) ? 18.0f : 28.0f, .wrap = true});
            form_.checkbox(ctx, "gui_ShouldEmulateEyeWiden", tr("vrcft.emulate_eye_widen"));
            form_.checkbox(ctx, "gui_ShouldEmulateEyeSquint", tr("vrcft.emulate_eye_squint"));
            form_.checkbox(ctx, "gui_ShouldEmulateEyebrows", tr("vrcft.emulate_eyebrows"));
        }
        ui::separator(ctx);
    }
    {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 24, .wrap = true});
        form_.checkbox(ctx, "gui_ROSC", tr("osc.receive"), {.tooltip = tr("osc.receive_tip")});
        if (form_.get<bool>("gui_ROSC") || direct)
            form_.checkbox(ctx, "gui_osc_oscquery", tr("osc.oscquery"), {.tooltip = tr("osc.oscquery_tip")});
    }
    const bool receive = form_.get<bool>("gui_ROSC");
    const bool query = form_.get<bool>("gui_osc_oscquery");
    const bool receiver = receive || (direct && !query);
    if (sends || receiver) {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        ui::text(ctx, tr("preferences.osc_address"), {.width = CUI_PX(address_width)});
        form_.entry(ctx, "gui_osc_address", parse_host);
        if (sends) port("gui_osc_port", "preferences.osc_port", port_width);
        else if (receiver) port("gui_osc_receiver_port", "osc_advanced.receiver_port", port_width);
    }
    if ((sends && receiver) || babble) {
        const auto row = ui::row(ctx, {.width = CUI_FILL, .gap = 12});
        if (babble) port("gui_babble_port", "osc_advanced.babble_port", address_width);
        ui::spacer(ctx);
        if (receiver) port("gui_osc_receiver_port", "osc_advanced.receiver_port", port_width);
    }
    if (receive && query) settings::hint(ctx, tr("preferences.fallback"));
}

}  // namespace etvr
