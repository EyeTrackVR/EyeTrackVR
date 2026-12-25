// Project Babble's mouth tracking, received on the port of VRCFaceTracking's Babble module (osc/babble_input.py)
#pragma once
#include <functional>
#include <memory>
#include <string_view>

#include "core/config.hpp"
#include "osc/pyvrcft_sender.hpp"
#include "osc/vrcft_app.hpp"

namespace etvr {

enum class BabbleState { Off, Waiting, Receiving, Blocked };  // Blocked: another program has the port

struct BabbleTiming {
    double poll_s = 0.25;    // how often the silence is looked at
    double silence_s = 2.0;  // without a shape for this long the mouth goes back to neutral
    double retry_s = 2.0;    // how often a taken port is tried again
};

namespace babble {

// The shapes in one packet, clamped to 0..1. Babble's eyes and bad values are left out
FaceShapes read_shapes(std::string_view packet);
// Every shape Babble can send, at 0
const FaceShapes& neutral_shapes();
// Lists the processes; so does should_offer()
bool app_running(const vrcft_app::ProcessCheck& running = vrcft_app::process_running);
// Babble runs, nothing sends its mouth to VRChat, and the user has not said to leave it that way
bool should_offer(const Settings& settings, const vrcft_app::ProcessCheck& running = vrcft_app::process_running);

}  // namespace babble

class BabbleInput {
public:
    // on_face runs on the input thread, once per camera frame. active turns false once Babble stops sending
    using OnFace = std::function<void(const FaceShapes& shapes, bool active)>;

    BabbleInput(int port, OnFace on_face, BabbleTiming timing = {});
    ~BabbleInput();  // stop()

    // Once per object. A port that cannot be used is retried in the background
    void start();
    // Hands on a neutral mouth first when one was being received
    void stop();
    BabbleState state() const;  // any thread; Off unless running

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
