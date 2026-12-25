// What contribution code throws, besides http::Error (no connection) and std::filesystem::filesystem_error
#pragma once
#include <stdexcept>
#include <string>

namespace etvr::contrib {

// Python's ValueError: refused input or state. what() is UTF-8 text shown to the user as it is
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The user paused or the verification was cancelled. The exact ciphertext and receipt remain for resume. what() is shown
class Paused : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

}  // namespace etvr::contrib
