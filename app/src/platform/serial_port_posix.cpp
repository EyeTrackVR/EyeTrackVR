#include <fcntl.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <system_error>

#if defined(__APPLE__)
#include <IOKit/serial/ioss.h>
#endif

#include "core/clock.hpp"
#include "platform/serial_port.hpp"

namespace etvr::serial {

namespace {

[[noreturn]] void fail(int code, const std::string& what) { throw std::system_error(code, std::generic_category(), what); }

#if defined(__linux__)
// struct termios2, whose header can't be included next to <termios.h>
struct AnyRateTermios {
    tcflag_t c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t c_line;
    cc_t c_cc[19];
    speed_t c_ispeed, c_ospeed;
};
constexpr unsigned long kGetTermios2 = _IOR('T', 0x2A, AnyRateTermios);
constexpr unsigned long kSetTermios2 = _IOW('T', 0x2B, AnyRateTermios);
constexpr tcflag_t kRateBits = 0010017, kAnyRate = 0010000;  // CBAUD, BOTHER
#endif

void set_rate(int fd, int baud) {
#if defined(__APPLE__)
    speed_t speed = static_cast<speed_t>(baud);
    const int result = ioctl(fd, IOSSIOSPEED, &speed);
#else
    AnyRateTermios settings{};
    int result = ioctl(fd, kGetTermios2, &settings);
    if (result == 0) {
        settings.c_cflag = (settings.c_cflag & ~kRateBits) | kAnyRate;
        settings.c_ispeed = settings.c_ospeed = static_cast<speed_t>(baud);
        result = ioctl(fd, kSetTermios2, &settings);
    }
#endif
    if (result != 0) fail(errno, "could not set the baud rate");
}

class PosixPort final : public Port {
public:
    PosixPort(const std::string& device, const PortOptions& options) : device_(device), timeout_(options.read_timeout_s) {
        // Without O_NONBLOCK open() waits for a modem's carrier
        do {
            fd_ = ::open(device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        } while (fd_ < 0 && errno == EINTR);
        if (fd_ < 0) fail(errno, "could not open " + device);
        try {
            if (fd_ >= FD_SETSIZE) fail(EMFILE, "could not open " + device);
            configure(options);
        } catch (...) {
            ::close(fd_);
            throw;
        }
    }
    ~PosixPort() override { ::close(fd_); }
    PosixPort(const PosixPort&) = delete;
    PosixPort& operator=(const PosixPort&) = delete;

    const std::string& device() const override { return device_; }

    size_t available() override {
        if (const size_t waiting = queued()) return waiting;
        // Readable without any bytes: the device is gone. Bytes may also have come just now
        if (!readable(0)) return 0;
        const size_t waiting = queued();
        if (!waiting) fail(ENXIO, device_ + " was disconnected");
        return waiting;
    }

    size_t read(void* out, size_t size) override {
        const double deadline = now_s() + timeout_;
        size_t done = 0;
        while (done < size) {
            const double left = deadline - now_s();
            if ((done && left <= 0) || !readable(std::max(0.0, left))) break;
            const ssize_t count = ::read(fd_, static_cast<char*>(out) + done, size - done);
            if (count == 0) fail(ENXIO, device_ + " was disconnected");
            if (count > 0)
                done += static_cast<size_t>(count);
            else if (errno != EINTR && errno != EAGAIN)
                fail(errno, "could not read from " + device_);
        }
        return done;
    }

    void discard_input() override {
        if (tcflush(fd_, TCIFLUSH) != 0) fail(errno, "could not clear the input of " + device_);
    }

private:
    void configure(const PortOptions& options) {
        // Python releases of the app and pyserial take the same lock
        if (options.exclusive && flock(fd_, LOCK_EX | LOCK_NB) != 0)
            fail(errno == EWOULDBLOCK ? EBUSY : errno, "could not lock " + device_);
        termios settings{};
        if (tcgetattr(fd_, &settings) != 0) fail(errno, "could not configure " + device_);
        settings.c_cflag &= ~static_cast<tcflag_t>(CSIZE | CSTOPB | PARENB | PARODD | CRTSCTS);
        settings.c_cflag |= CLOCAL | CREAD | CS8;
        settings.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ISIG | IEXTEN | ECHOCTL | ECHOKE);
        settings.c_oflag &= ~static_cast<tcflag_t>(OPOST | ONLCR | OCRNL);
        settings.c_iflag &= ~static_cast<tcflag_t>(INLCR | IGNCR | ICRNL | IGNBRK | PARMRK | INPCK | ISTRIP | IXON |
                                                  IXOFF | IXANY);
        settings.c_cc[VMIN] = 0;
        settings.c_cc[VTIME] = 0;
        // A usual rate first: some drivers take the settings only with a rate they know
        cfsetspeed(&settings, B115200);
        if (tcsetattr(fd_, TCSANOW, &settings) != 0) fail(errno, "could not configure " + device_);
        if (options.baud != 115200) set_rate(fd_, options.baud);
        // A device without these lines, such as a pseudo terminal, is fine
        int lines = TIOCM_DTR | TIOCM_RTS;
        if (ioctl(fd_, TIOCMBIS, &lines) != 0 && errno != EINVAL && errno != ENOTTY) fail(errno, "could not configure " + device_);
    }

    size_t queued() {
        int count = 0;
        if (ioctl(fd_, FIONREAD, &count) != 0) fail(errno, device_ + " was disconnected");
        return count > 0 ? static_cast<size_t>(count) : 0;
    }

    // select(): poll() doesn't work with devices on macOS
    bool readable(double timeout_s) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(fd_, &ready);
        timeval wait{};
        wait.tv_sec = static_cast<time_t>(timeout_s);
        wait.tv_usec = static_cast<suseconds_t>((timeout_s - static_cast<double>(wait.tv_sec)) * 1e6);
        const int count = select(fd_ + 1, &ready, nullptr, nullptr, &wait);
        if (count < 0 && errno != EINTR) fail(errno, device_ + " was disconnected");
        return count > 0;
    }

    const std::string device_;
    const double timeout_;
    int fd_ = -1;
};

}  // namespace

std::unique_ptr<Port> open_port(const std::string& device, const PortOptions& options) {
    return std::make_unique<PosixPort>(device, options);
}

}  // namespace etvr::serial
