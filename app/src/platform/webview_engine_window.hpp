// The contribution check's window in the downloaded browser. Linux only
#pragma once
#include <functional>

#include "core/paths.hpp"
#include "platform/webview.hpp"

namespace etvr::webview {

// run() of webview.hpp with that program (installed_engine). Navigation away from options.url is refused.
// SIGTERM only closes the window and stays blocked afterwards, so that nothing is left behind in the temporary folder
void run_engine(const paths::fs::path& program, const Options& options, const std::function<void(Window&)>& control);

}  // namespace etvr::webview
