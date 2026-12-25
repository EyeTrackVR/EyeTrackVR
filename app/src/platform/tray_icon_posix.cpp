// Python has a tray icon on Windows only; elsewhere the app minimizes to the dock or taskbar
#include "platform/tray_icon.hpp"

namespace etvr {

struct TrayIcon::Impl {};

bool TrayIcon::supported() { return false; }
bool TrayIcon::signal_existing() { return false; }
TrayIcon::TrayIcon(std::string, std::filesystem::path, std::function<void()>, std::function<void()>, Labels) {}
TrayIcon::~TrayIcon() = default;
bool TrayIcon::start(double) { return false; }
void TrayIcon::stop() {}
bool TrayIcon::running() const { return false; }
void TrayIcon::set_status(const std::string&, const std::string&) {}

}  // namespace etvr
