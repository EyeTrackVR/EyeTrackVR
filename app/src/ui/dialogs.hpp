// Small modal questions and messages (ui_dialog.py). They return at once and answer through a callback on the UI thread;
// one is shown at a time, in the order asked. Callable from any thread
#pragma once
#include <cui/cui.h>

#include <functional>
#include <optional>
#include <string>

namespace etvr::dialogs {

// Yes or No; Escape is No. destructive makes No the answer to Return and highlights neither
void ask_yes_no(std::string title, std::string message, std::function<void(bool yes)> answer, bool destructive = false);

// Yes or No, or the two choices named by yes and no; Escape is nullopt: not answered yet
void ask_yes_no_later(std::string title, std::string message, std::function<void(std::optional<bool>)> answer, std::string yes = {},
                      std::string no = {});

// A question about something that cannot be undone. confirm is the text of the button that does it
void ask_confirm(std::string heading, std::string message, std::string confirm, std::function<void(bool confirmed)> answer);

void show_info(std::string title, std::string message, std::function<void()> closed = {});
void show_warning(std::string title, std::string message, std::function<void()> closed = {});
void show_error(std::string title, std::string message, std::function<void()> closed = {});

// UI thread: draws the current one. The shell calls it at the end of every frame
void frame(cui_ctx* ctx);
// True while one is shown
bool active();
// Closes all of them without an answer
void clear();

}  // namespace etvr::dialogs
