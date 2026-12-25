// A user data folder for the whole test program: the real one is never touched
#pragma once
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"

// paths::user_data_dir() in a temporary folder. Call it before anything that uses the real one
inline const etvr::paths::fs::path& temp_user_data() {
    static const etvr::private_files::TempDir home("etvr-contrib-");
    static const bool moved = [] {
        for (const char* name : {"HOME", "XDG_CONFIG_HOME", "LOCALAPPDATA"}) etvr::os::set_env(name, etvr::paths::to_utf8(home.path()));
        return true;
    }();
    (void)moved;
    return etvr::paths::user_data_dir();
}
