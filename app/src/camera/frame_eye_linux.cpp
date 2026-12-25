// The connection to dsp_service, which hands out its memory over an abstract unix socket
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstring>
#include <span>
#include <system_error>
#include <utility>

#include <fmt/format.h>

#include "camera/frame_eye.hpp"
#include "core/log.hpp"

namespace etvr {
namespace {

const log::Logger logger("frame_eye");

constexpr off_t kCtrlMapOffset = 0x80000000;  // where the dma-buf has its control block
constexpr uint32_t kRequestMemoryOnly = 0;    // no messages, no change of the streaming state
constexpr int kMaxFds = 4;

[[noreturn]] void fail(const char* what) { throw std::system_error(errno, std::generic_category(), what); }

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0) close(fd_);
    }
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    int get() const { return fd_; }

private:
    int fd_;
};

// One region of the memory, read only
class Mapping {
public:
    Mapping() = default;
    Mapping(int fd, off_t offset) : data_(mmap(nullptr, kFrameEyeRegionBytes, PROT_READ, MAP_SHARED, fd, offset)) {
        if (data_ == MAP_FAILED) {
            data_ = nullptr;
            fail("mmap");
        }
    }
    ~Mapping() {
        if (data_) munmap(data_, kFrameEyeRegionBytes);
    }
    Mapping(Mapping&& other) noexcept : data_(std::exchange(other.data_, nullptr)) {}
    Mapping& operator=(Mapping&& other) noexcept {
        std::swap(data_, other.data_);
        return *this;
    }
    explicit operator bool() const { return data_ != nullptr; }
    uint8_t* bytes() const { return static_cast<uint8_t*>(data_); }
    std::span<const uint32_t> words() const { return {static_cast<const uint32_t*>(data_), kFrameEyeRegionBytes / 4}; }

private:
    void* data_ = nullptr;
};

class DspClient final : public FrameEyeClient {
public:
    DspClient(std::string name, std::vector<uint32_t> candidates) : name_(std::move(name)), candidates_(std::move(candidates)) {}

    void connect() override {
        socket_ = Fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket_.get() < 0) fail("socket");
        const timeval limit{2, 0};
        setsockopt(socket_.get(), SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        setsockopt(socket_.get(), SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (name_.size() + 1 > sizeof(address.sun_path)) throw std::invalid_argument("the socket's name is too long");
        std::memcpy(address.sun_path + 1, name_.data(), name_.size());
        const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name_.size());
        if (::connect(socket_.get(), reinterpret_cast<const sockaddr*>(&address), size) != 0) fail("connect");

        // The service sends its memory first, then waits for the request
        memory_ = receive_memory();
        if (memory_.get() < 0) throw std::runtime_error("dsp_service sent no shared-memory fd");
        if (send(socket_.get(), &kRequestMemoryOnly, sizeof(kRequestMemoryOnly), MSG_NOSIGNAL) < 0) fail("send");
        // Touching a mapping past the end of an ordinary fd is SIGBUS, which would kill the whole app
        const off_t bytes = lseek(memory_.get(), 0, SEEK_END);
        if (bytes < 0) fail("lseek");
        if (bytes < static_cast<off_t>(kFrameEyeRegionBytes))
            throw std::runtime_error(fmt::format("dsp_service memory is only {} bytes", bytes));
        data_ = Mapping(memory_.get(), 0);
        probe(bytes);
    }

    const FrameEyeLayout& layout() const override { return layout_; }

    double read_fps() const override {
        const float fps = std::bit_cast<float>(word(layout_.fps));
        return fps > 0.0f && fps <= 240.0f ? fps : 0.0;
    }

    uint32_t read_index(EyeId eye) const override { return word(eye_ring(layout_, eye).idx); }

    cv::Mat slot(EyeId eye, uint32_t idx) const override {
        const size_t offset = size_t{layout_.ctrl_base} + eye_ring(layout_, eye).ring + size_t{idx} * layout_.slot_stride;
        return cv::Mat(layout_.height, layout_.width, CV_8UC1, data_.bytes() + offset);
    }

    // Unread messages fill the socket and upset the service
    void drain() override {
        std::array<char, 4096> dropped;
        for (;;) {
            const ssize_t count = recv(socket_.get(), dropped.data(), dropped.size(), MSG_DONTWAIT);
            if (count > 0) continue;
            if (count == 0) throw std::runtime_error("dsp_service closed the connection");
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            throw std::runtime_error(fmt::format("dsp_service connection lost: {}", std::generic_category().message(errno)));
        }
    }

private:
    // Atomic: the service writes these words while we read, and a frame is complete before its index is
    uint32_t word(uint32_t offset) const {
        const uint8_t* at = (ctrl_ ? ctrl_ : data_).bytes() + layout_.ctrl_base + offset;
        return reinterpret_cast<const std::atomic<uint32_t>*>(at)->load(std::memory_order_acquire);
    }

    Fd receive_memory() const {
        std::array<char, 256> message;
        alignas(cmsghdr) std::array<char, CMSG_SPACE(kMaxFds * sizeof(int))> control{};
        iovec part{message.data(), message.size()};
        msghdr header{};
        header.msg_iov = &part;
        header.msg_iovlen = 1;
        header.msg_control = control.data();
        header.msg_controllen = control.size();
        ssize_t count;
        do {
            count = recvmsg(socket_.get(), &header, MSG_CMSG_CLOEXEC);
        } while (count < 0 && errno == EINTR);
        if (count < 0) fail("recvmsg");
        Fd first;
        for (cmsghdr* entry = CMSG_FIRSTHDR(&header); entry; entry = CMSG_NXTHDR(&header, entry)) {
            if (entry->cmsg_level != SOL_SOCKET || entry->cmsg_type != SCM_RIGHTS) continue;
            for (size_t at = 0; CMSG_LEN(at + sizeof(int)) <= entry->cmsg_len; at += sizeof(int)) {
                int received = -1;
                std::memcpy(&received, CMSG_DATA(entry) + at, sizeof(received));
                Fd owned(received);
                if (first.get() < 0) first = std::move(owned);
            }
        }
        return first;
    }

    bool is_dma_buf() const {
        std::array<char, 256> target;
        const std::string link = fmt::format("/proc/self/fd/{}", memory_.get());
        const ssize_t size = readlink(link.c_str(), target.data(), target.size());
        const std::string_view text(target.data(), size > 0 ? static_cast<size_t>(size) : 0);
        return text.starts_with("/dmabuf") || text.starts_with("anon_inode:dmabuf");
    }

    // Finds the control block, or says why there is none
    void probe(off_t bytes) {
        std::string reasons;
        const auto rejected = [&](const std::string& reason) { reasons += (reasons.empty() ? "" : "; ") + reason; };
        // A dma-buf's driver checks the offset itself
        if (is_dma_buf() || bytes >= kCtrlMapOffset + static_cast<off_t>(kFrameEyeRegionBytes)) {
            try {
                ctrl_ = Mapping(memory_.get(), kCtrlMapOffset);
            } catch (const std::system_error& e) {
                rejected(fmt::format("ctrl mapping: {}", e.what()));
            }
        }
        if (ctrl_ && find_layout(ctrl_, "ctrl", rejected)) return;
        ctrl_ = Mapping();
        if (find_layout(data_, "data", rejected)) return;
        const bool unset = std::all_of(candidates_.begin(), candidates_.end(), [&](uint32_t base) {
            return data_.words()[(size_t{base} + FrameEyeLayout{}.fps) / 4] == 0;
        });
        if (unset) throw EyeCamerasNotReady(steamvr_eye_tracking_allowed() == false);
        throw std::runtime_error("unrecognized dsp_service layout (" + reasons + ")");
    }

    template <class Rejected>
    bool find_layout(const Mapping& mapping, const char* which, const Rejected& rejected) {
        for (const uint32_t base : candidates_) {
            FrameEyeLayout layout;
            layout.ctrl_base = base;
            const std::string reason = validate_layout(mapping.words(), layout);
            if (reason.empty()) {
                logger.info("Steam Frame eye cameras: control block at {}+0x{:x}", which, base);
                layout_ = layout;
                return true;
            }
            rejected(fmt::format("{}+0x{:x}: {}", which, base, reason));
        }
        return false;
    }

    const std::string name_;
    const std::vector<uint32_t> candidates_;
    Fd socket_, memory_;
    Mapping data_;
    Mapping ctrl_;  // empty when data_ holds the control block
    FrameEyeLayout layout_;
};

}  // namespace

std::unique_ptr<FrameEyeClient> make_dsp_client(std::string name, std::vector<uint32_t> ctrl_base_candidates) {
    return std::make_unique<DspClient>(std::move(name), std::move(ctrl_base_candidates));
}

}  // namespace etvr
