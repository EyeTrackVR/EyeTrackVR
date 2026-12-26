// The default output mode: eye samples and Babble's mouth through the built-in VRCFT client (osc/pyvrcft_sender.py)
#pragma once
#include <map>
#include <memory>
#include <string>

#include "core/config.hpp"
#include "core/eye.hpp"
#include "osc/expressions.hpp"
#include "osc/vrcft_client.hpp"

namespace etvr {

// Weights 0..1 for some of the shapes
using FaceShapes = std::map<vrcft::Shape, double>;

// Pupil dilation 0..1 (clamped) as an approximate diameter in mm
double dilation_to_mm(double dilation);
// Port for avatar changes, or 0 for any: the fixed port is used only with receiving and OSCQuery both off
int pyvrcft_receive_port(const Settings& settings);
// send_host is already resolved when the setting is "auto"
VrcftClientOptions pyvrcft_client_options(const Settings& settings, const std::string& send_host, VrcftClientDeps deps = {});

// Output methods may be called from different threads and do nothing before start()
class PyVrcftSender {
public:
    PyVrcftSender();
    ~PyVrcftSender();  // stop()

    // Throws std::exception when the client cannot start
    void start(const Settings& settings, const std::string& send_host, VrcftClientDeps deps = {});
    // Uses a client that was built elsewhere and leaves starting it to the caller (tests)
    void attach(std::shared_ptr<VrcftClient> client, const vrcft::GazeLimits& limits);
    void stop();
    // Null when stopped
    std::shared_ptr<VrcftClient> client() const;

    void output_eye_info(EyeId eye, const EyeInfo& info, const Config& config);
    void output_eyebrow_info(EyeId eye, double brow, const Config& config);
    // active turns false when the mouth input stops
    void output_face(const FaceShapes& shapes, bool active);

    // A copy of the values held now
    vrcft::UnifiedTrackingData data() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
