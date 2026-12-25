#include "contrib/data_collection.hpp"

#include <thread>
#include <utility>

#include "camera/frame_eye.hpp"
#include "contrib/capture_files.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "core/ui_thread.hpp"
#include "platform/os.hpp"

namespace etvr::contrib {
namespace {
const log::Logger logger("data_collection");
}

struct DataCollection::Impl {
    // One recording, from start() until the listener's finished. Calls for the UI hold it weakly, so none comes after its end
    struct Session {
        CaptureListener listener;
        Event cancel;
        // The camera each queue was attached to: the eye may have another one when the recording ends
        std::vector<std::pair<Camera*, std::shared_ptr<FrameQueue>>> attached;
        std::optional<paths::fs::path> zip;  // the worker's until it was joined
        std::thread worker;
    };

    const ConfigStore& store;
    const RunningEyes running_eyes;
    const CollectionTools tools;
    std::shared_ptr<Session> session;

    static void post(const std::weak_ptr<Session>& target, std::function<void(Session&)> work) {
        ui_thread::post([target, work = std::move(work)] {
            if (const auto alive = target.lock()) work(*alive);
        });
    }

    void work(const std::weak_ptr<Session>& weak, Session& current, std::vector<CollectionRun::Eye> eyes, bool use_overlay) {
        log::set_thread_name("data-collection");
        CollectionRun::Events events;
        events.status = [weak](const std::string& text) {
            post(weak, [text](Session& s) {
                if (s.listener.status) s.listener.status(text);
            });
        };
        events.progress = [weak](int now, int total) {
            post(weak, [now, total](Session& s) {
                if (s.listener.progress) s.listener.progress(now, total);
            });
        };
        events.ready = [&current](const paths::fs::path& zip) { current.zip = zip; };
        CollectionRun(store, std::move(eyes), use_overlay, current.cancel, std::move(events), tools).run();

        for (const auto& [camera, queue] : current.attached) camera->remove_extra_output(queue);
        if (models_paused_for_recording().is_set()) {
            models_paused_for_recording().clear();
            logger.info("Tracking resumed after data collection");
        }
        post(weak, [this](Session&) { finish(); });
    }

    void finish() {
        const std::shared_ptr<Session> done = end();
        if (done->listener.finished) done->listener.finished(done->zip);
    }

    // Waits for the worker. A recording stopped before now keeps no ZIP
    std::shared_ptr<Session> end() {
        session->worker.join();
        if (session->cancel.is_set() && session->zip) {
            discard_capture(*session->zip);
            session->zip.reset();
        }
        return std::exchange(session, nullptr);
    }
};

DataCollection::DataCollection(const ConfigStore& store, RunningEyes running_eyes, CollectionTools tools)
    : impl_(new Impl{store, std::move(running_eyes), std::move(tools), nullptr}) {}

DataCollection::~DataCollection() {
    if (!impl_->session) return;
    impl_->session->cancel.set();
    impl_->end();
}

void DataCollection::prepare() { sweep_captures(); }

bool DataCollection::start(bool use_overlay, CaptureListener listener) {
    if (impl_->session) return false;
    auto session = std::make_shared<Impl::Session>();
    session->listener = std::move(listener);
    std::vector<CollectionRun::Eye> eyes;
    for (const RecordedEye& eye : impl_->running_eyes()) {
        eyes.push_back({eye.eye, std::make_shared<FrameQueue>(CollectionRun::kQueueFrames)});
        eye.camera->add_extra_output(eyes.back().frames);
        session->attached.emplace_back(eye.camera, eyes.back().frames);
    }
    const auto& status = session->listener.status;
    if (eyes.empty()) {
        if (status) status(tr("data_collection.status_no_cameras"));
        return false;
    }
    if (os::is_steam_frame()) {
        // Its CPU can't run the tracking models and record both eyes at 90 fps
        models_paused_for_recording().set();
        logger.info("Tracking paused while data collection records");
    }
    impl_->session = session;
    if (status) status(tr("data_collection.status_starting"));
    session->worker = std::thread([impl = impl_.get(), weak = std::weak_ptr(session), current = session.get(), eyes = std::move(eyes),
                                   use_overlay]() mutable { impl->work(weak, *current, std::move(eyes), use_overlay); });
    return true;
}

void DataCollection::stop() {
    if (impl_->session) impl_->session->cancel.set();
}

bool DataCollection::running() const { return impl_->session != nullptr; }

void DataCollection::discard(const paths::fs::path& zip) { discard_capture(zip); }

}  // namespace etvr::contrib
