#include <string>
#include <vector>

#include "ui/startup.hpp"
#ifdef _WIN32
#include "platform/win_util.hpp"

#include <shellapi.h>
#endif

int main(int argc, char** argv) {
    std::vector<std::string> args;
#ifdef _WIN32
    // argv has lost what the system's code page can't hold
    if (wchar_t** const wide = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; i++) args.push_back(etvr::win::utf8(wide[i]));
        LocalFree(wide);
        return etvr::run_app(args);
    }
#endif
    args.assign(argv + 1, argv + argc);
    return etvr::run_app(args);
}
