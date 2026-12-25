#include "doctest.h"
#include "platform/tray_icon.hpp"

using etvr::TrayIcon;

#if !defined(_WIN32)
TEST_CASE("there is no tray icon outside Windows") {
    CHECK(!TrayIcon::supported());
    CHECK(!TrayIcon::signal_existing());
    TrayIcon tray("tip", "", [] {}, [] {}, {});
    CHECK(!tray.start());
    CHECK(!tray.running());
    tray.set_status("status", "tip");
    tray.stop();
}
#endif
