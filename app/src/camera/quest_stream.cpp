#include "camera/quest_stream.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "camera/byte_order.hpp"
#include "camera/source_address.hpp"
#include "core/log.hpp"
#include "core/sync.hpp"
#include "platform/net.hpp"

namespace etvr {
namespace {

const log::Logger logger("quest_stream");

constexpr std::string_view kMagic = "ETVS";
constexpr uint8_t kVersion = 1;
constexpr double kConnectTimeoutS = 2.0;
constexpr double kQuietTimeoutS = 3.0;  // no frame for this long: reconnect
constexpr double kRetryS = 1.0;
// The Quest's clock may run this much faster or slower than ours (far more than a real crystal does)
constexpr double kClockDrift = 1e-3;

struct WantedEyes {
    bool left = false;
    bool right = false;
    bool operator==(const WantedEyes&) const = default;
};

}  // namespace

bool is_quest_stream_source(const CaptureSource& source) { return source_address::after_scheme(source, kQuestStreamSourcePrefix).has_value(); }
std::optional<EyeId> quest_stream_side(const CaptureSource& source) { return source_address::side(source, kQuestStreamSourcePrefix); }

QuestFrameHeader parse_quest_frame_header(std::string_view raw) {
    if (raw.size() < kQuestFrameHeaderBytes) throw std::invalid_argument("a cut off frame header");
    using byte_order::load_be;
    QuestFrameHeader header;
    header.type = load_be<uint8_t>(raw.data());
    header.side = load_be<uint8_t>(raw.data() + 1);
    header.codec = load_be<uint8_t>(raw.data() + 2);
    header.flags = load_be<uint8_t>(raw.data() + 3);
    header.seq = load_be<uint32_t>(raw.data() + 4);
    header.captured_us = load_be<uint64_t>(raw.data() + 8);
    header.sent_us = load_be<uint64_t>(raw.data() + 16);
    header.length = load_be<uint32_t>(raw.data() + 24);
    return header;
}

std::string quest_stream_hello(bool left, bool right) {
    std::string hello(kMagic);
    byte_order::append_be(hello, kVersion);
    byte_order::append_be(hello, static_cast<uint8_t>((left ? 1 : 0) | (right ? 2 : 0)));
    byte_order::append_be(hello, uint16_t{0});
    return hello;
}

std::string quest_stream_ack(uint32_t seq) {
    std::string ack;
    byte_order::append_be(ack, seq);
    return ack;
}

double QuestClockOffset::update(double sent_s, double arrived_s) {
    const double sample = arrived_s - sent_s;
    offset_ = offset_ ? std::min(sample, *offset_ + kClockDrift * std::max(0.0, arrived_s - at_)) : sample;
    at_ = arrived_s;
    return *offset_;
}

struct QuestStream::Impl {
    ConfigStore& store;
    const std::function<std::vector<QuestDevice>()> devices;
    Event stopping;
    std::thread thread;
    std::atomic<bool> connected{false};

    std::mutex socket_mutex;
    net::TcpSocket* socket = nullptr;  // the open one, for stop()

    std::mutex pictures_mutex;
    std::condition_variable new_picture;
    std::array<std::optional<QuestStreamPicture>, 2> pictures;  // left, right
    int64_t count = 0;

    Impl(ConfigStore& config, std::function<std::vector<QuestDevice>()> list) : store(config), devices(std::move(list)) {}

    WantedEyes wanted() const {
        const auto config = store.get();
        return {quest_stream_side(config->left_eye.capture_source) == EyeId::Left,
                quest_stream_side(config->right_eye.capture_source) == EyeId::Right};
    }

    std::optional<QuestDevice> streaming_device() const {
        for (QuestDevice& device : devices()) {
            if (device.mode == kQuestModeStream && device.stream_port) return std::move(device);
        }
        return std::nullopt;
    }

    void set_socket(net::TcpSocket* open) {
        std::lock_guard lock(socket_mutex);
        socket = open;
        if (open && stopping.is_set()) open->shutdown();
    }

    void run() {
        while (!stopping.is_set()) {
            const WantedEyes eyes = wanted();
            const auto device = eyes == WantedEyes{} ? std::nullopt : streaming_device();
            if (!device) {
                stopping.wait_for(0.25);
                continue;
            }
            try {
                auto open = net::TcpSocket::connect(device->address, static_cast<uint16_t>(device->stream_port), kConnectTimeoutS);
                const struct Registered {
                    Registered(Impl& owner, net::TcpSocket& socket) : impl(owner) { impl.set_socket(&socket); }
                    ~Registered() { impl.set_socket(nullptr); }
                    Impl& impl;
                } registered(*this, open);
                open.set_no_delay(true);
                open.send_all(quest_stream_hello(eyes.left, eyes.right));
                connected = true;
                receive(open, eyes);
            } catch (const std::system_error& e) {
                logger.debug("Quest stream: {}", e.what());
            }
            connected = false;
            {
                std::lock_guard lock(pictures_mutex);
                pictures = {};
            }
            stopping.wait_for(kRetryS);
        }
    }

    // Reads frames until the connection ends or the wanted eyes change
    void receive(net::TcpSocket& open, const WantedEyes& eyes) {
        QuestClockOffset clock;
        std::array<char, kQuestFrameHeaderBytes> raw;
        std::string payload;
        while (!stopping.is_set() && wanted() == eyes) {
            if (!open.read_exact(raw.data(), raw.size(), kQuietTimeoutS)) return;
            const QuestFrameHeader header = parse_quest_frame_header({raw.data(), raw.size()});
            if (header.type != kQuestFrameType || header.side >= pictures.size() || header.length > kQuestMaxFrameBytes) {
                logger.warning("Quest stream: unexpected data, reconnecting.");
                return;
            }
            payload.resize(header.length);
            if (!open.read_exact(payload.data(), payload.size(), kQuietTimeoutS)) return;
            const double arrived = now_s();
            // Acknowledged before anything else: this is what lets the Quest send the next one
            open.send_all(quest_stream_ack(header.seq));
            if (header.codec != kQuestCodecJpeg) continue;
            const double offset = clock.update(static_cast<double>(header.sent_us) / 1e6, arrived);
            {
                std::lock_guard lock(pictures_mutex);
                auto& picture = pictures[header.side];
                if (!picture) picture.emplace();
                picture->jpeg.swap(payload);  // the old picture's memory takes the next one
                picture->count = ++count;
                // Never later than now: the tracker reads the age of a picture from this
                picture->capture_ts = std::min(arrived, static_cast<double>(header.captured_us) / 1e6 + offset);
            }
            new_picture.notify_all();
        }
    }
};

QuestStream::QuestStream(ConfigStore& store, std::function<std::vector<QuestDevice>()> devices)
    : impl_(std::make_unique<Impl>(store, std::move(devices))) {}
QuestStream::~QuestStream() { stop(); }

void QuestStream::start() {
    if (impl_->thread.joinable() || impl_->stopping.is_set()) return;
    impl_->thread = std::thread([impl = impl_.get()] {
        log::set_thread_name("QuestStream");
        try {
            impl->run();
        } catch (const std::exception& e) {
            logger.error("The Quest stream stopped: {}", e.what());
        }
    });
}

void QuestStream::stop() {
    impl_->stopping.set();
    {
        std::lock_guard lock(impl_->socket_mutex);
        if (impl_->socket) impl_->socket->shutdown();
    }
    if (impl_->thread.joinable()) impl_->thread.join();
}

std::optional<QuestStreamPicture> QuestStream::latest(EyeId eye, std::optional<int64_t> after_count, double timeout_s) const {
    if (eye != EyeId::Left && eye != EyeId::Right) return std::nullopt;
    const auto& picture = impl_->pictures[eye == EyeId::Left ? 0 : 1];
    std::unique_lock lock(impl_->pictures_mutex);
    const bool is_new = impl_->new_picture.wait_for(lock, std::chrono::duration<double>(std::max(0.0, timeout_s)),
                                                    [&] { return picture && picture->count != after_count; });
    return is_new ? picture : std::nullopt;
}

bool QuestStream::connected() const { return impl_->connected; }

namespace quest_stream {

std::optional<QuestStreamPicture> latest(EyeId eye, std::optional<int64_t> after_count, double timeout_s) {
    const auto link = quest_link::current();
    if (const QuestStream* stream = link ? link->stream() : nullptr) return stream->latest(eye, after_count, timeout_s);
    sleep_s(timeout_s);
    return std::nullopt;
}

}  // namespace quest_stream

}  // namespace etvr
