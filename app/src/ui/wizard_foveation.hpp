// The setup wizard's foveated rendering step: the switch, where the gaze goes on this PC, and one button for the tools that
// games need (Windows)
#pragma once
#include <cui/cui.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "core/config.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "vr/dfr_setup.hpp"
#include "vr/foveation_support.hpp"

namespace etvr {

class DfrController;

// What this PC has for foveated rendering
struct FoveationFacts {
    bool has_routes = false;  // the gaze goes somewhere: Windows and Linux
    bool steamvr = false;
    std::string runtime;            // the active OpenXR runtime's name, "" without one
    bool runtime_steamvr = false;   // it is SteamVR's
    bool pimax_applies = false;     // PimaxMagic4All works in SteamVR games
    bool pimax_installed = false;   // with its system files
    bool quad_views_installed = false;

    static FoveationFacts look(const paths::fs::path& tool_dir);  // reads files and the registry
};

struct WizardFoveationDeps {
    std::function<bool()> supported = foveation_support::supported;
    bool installable = os::kIsWindows;
    std::function<FoveationFacts(const paths::fs::path& tool_dir)> look = FoveationFacts::look;
    std::function<paths::fs::path(const paths::fs::path& tool_dir, const std::function<void(dfr_setup::Step)>& progress)> install =
        [](const paths::fs::path& tool_dir, const std::function<void(dfr_setup::Step)>& progress) { return dfr_setup::run(tool_dir, progress); };
};

class WizardFoveation {
public:
    // config and dfr must outlive this
    WizardFoveation(ConfigStore& config, DfrController& dfr, WizardFoveationDeps deps);
    ~WizardFoveation();  // does not wait for an install
    WizardFoveation(const WizardFoveation&) = delete;

    bool supported() const { return deps_.supported(); }  // false: no step for it
    void reset();  // a new walk through setup
    void look();   // finds out in the background what is installed
    void frame(cui_ctx* ctx);
    // Stores "turn on automatically", when the step showed it
    void save_auto_choice();

private:
    enum class Install { Idle, Starting, Download, DownloadQuadViews, SystemFiles };

    void install();
    bool finish_install(const paths::fs::path& tool_dir);
    bool auto_choice_shown() const;
    void reach(cui_ctx* ctx);
    void tools(cui_ctx* ctx);

    ConfigStore& config_;
    DfrController& dfr_;
    WizardFoveationDeps deps_;
    std::optional<FoveationFacts> facts_;  // empty until the first look is done
    bool auto_choice_ = false;
    Install install_ = Install::Idle;
    std::optional<dfr_setup::Failure> failure_;
    std::optional<paths::fs::path> installed_;  // where the tools went: the next look finishes the setup
    bool looking_ = false, look_again_ = false;
    std::thread look_thread_;
    std::shared_ptr<int> alive_ = std::make_shared<int>();  // posted work checks it
};

}  // namespace etvr
