#include "platform/win_util.hpp"

#include "core/log.hpp"
#include "platform/named_mutex.hpp"

namespace etvr {
namespace {
const log::Logger logger("foveation_gaze_sender");
}

bool NamedMutex::acquire() {
    if (handle_) return true;
    handle_ = CreateMutexW(nullptr, FALSE, win::wide(name_).c_str());
    if (!handle_) logger.warning("Foveation gaze: could not create mutex {} (error {})", name_, GetLastError());
    return handle_ != nullptr;
}

void NamedMutex::release() {
    if (handle_) CloseHandle(std::exchange(handle_, nullptr));
}

std::optional<bool> NamedMutex::exists(const std::string& name) {
    return win::Handle(OpenMutexW(SYNCHRONIZE, FALSE, win::wide(name).c_str())) != nullptr;
}

}  // namespace etvr
