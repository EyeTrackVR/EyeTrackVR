#include <system_error>
#include <thread>
#include <utility>

#include "core/log.hpp"
#include "core/sync.hpp"
#include "platform/process.hpp"
#include "ui/file_dialog.hpp"

namespace etvr::native {

namespace {

const log::Logger logger("ui");

constexpr int kChosen = 0, kClosed = 1;  // zenity's and kdialog's exit codes

std::vector<std::string> zenity(const FileQuestion& question) {
    std::vector<std::string> args = {"zenity", "--file-selection", "--title=" + question.title,
                                     "--file-filter=" + question.type_name + " | *." + question.extension};
    if (question.save) args.insert(args.end(), {"--save", "--confirm-overwrite", "--filename=" + question.name});
    return args;
}

std::vector<std::string> kdialog(const FileQuestion& question) {
    return {"kdialog", "--title", question.title, question.save ? "--getsavefilename" : "--getopenfilename",
            question.save ? question.name : ".", "*." + question.extension + "|" + question.type_name};
}

// A thread waits for the program that shows the dialog
class Waiting final : public FileChooser {
public:
    Waiting(FileQuestion question, FileChosen chosen)
        : thread_([this, question = std::move(question), chosen = std::move(chosen)] {
              std::optional<paths::fs::path> file = ask(question);
              if (!closed_.is_set()) chosen(std::move(file));
          }) {}
    ~Waiting() override {
        closed_.set();
        thread_.join();
    }

private:
    std::optional<paths::fs::path> ask(const FileQuestion& question) const {
        process::RunOptions options;
        options.timeout_s = -1;
        options.directory = paths::home_dir();  // where the dialog starts
        options.env = process::host_environment();
        options.capture = true;
        options.cancel = &closed_;
        for (const auto& args : {zenity(question), kdialog(question)}) {
            try {
                process::RunResult result = process::run(args, options);
                if (result.timed_out || result.code == kClosed) return paths::fs::path();
                while (!result.out.empty() && result.out.back() == '\n') result.out.pop_back();
                if (result.code == kChosen && !result.out.empty()) return paths::from_utf8(result.out);
                logger.warning("{} showed no file dialog: {}", args[0], process::exit_reason(result.code));
            } catch (const std::system_error&) {  // not installed
            }
        }
        return std::nullopt;
    }

    Event closed_;
    std::thread thread_;  // last: it uses the others
};

}  // namespace

std::unique_ptr<FileChooser> choose_file(void*, const FileQuestion& question, FileChosen chosen) {
    return std::make_unique<Waiting>(question, std::move(chosen));
}

}  // namespace etvr::native
