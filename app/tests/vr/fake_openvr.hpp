// Stand-ins for SteamVR's session and its overlays, for the tests of the dashboard and the companion process
#pragma once
#include <deque>
#include <vector>

#include "vr/openvr_loader.hpp"

struct FakeOverlays final : etvr::OpenVrOverlays {
    static constexpr Handle kPanel = 11, kThumbnail = 12, kMarker = 21;

    std::deque<std::pair<float, float>> clicks;  // from the bottom left
    std::vector<std::pair<Handle, cv::Mat>> images;
    std::vector<Matrix34> transforms;
    std::vector<bool> shown;  // the marker's changes
    std::vector<Handle> destroyed;
    std::pair<float, float> mouse_scale;
    bool broken = false;

    int images_of(Handle overlay) const {
        int count = 0;
        for (const auto& image : images) count += image.first == overlay;
        return count;
    }

    std::pair<Handle, Handle> create_dashboard_overlay(const std::string&, const std::string&) override {
        if (broken) throw etvr::OpenVrOverlayError(::vr::VROverlayError_KeyInUse, "OverlayError_KeyInUse");
        return {kPanel, kThumbnail};
    }
    Handle create_overlay(const std::string&, const std::string&) override { return kMarker; }
    void destroy(Handle overlay) override { destroyed.push_back(overlay); }
    void set_width(Handle, float) override {}
    void set_mouse_input(Handle, float width, float height) override { mouse_scale = {width, height}; }
    void set_image(Handle overlay, const cv::Mat& rgba) override {
        if (broken) throw etvr::OpenVrOverlayError(::vr::VROverlayError_RequestFailed, "OverlayError_RequestFailed");
        images.emplace_back(overlay, rgba.clone());
    }
    void set_image_file(Handle, const etvr::paths::fs::path&) override {}
    void set_head_transform(Handle, const Matrix34& matrix) override { transforms.push_back(matrix); }
    void set_visible(Handle, bool visible) override { shown.push_back(visible); }
    bool poll_event(Handle, etvr::OpenVrEvent& event) override {
        if (clicks.empty()) return false;
        event.type = ::vr::VREvent_MouseButtonDown;
        std::tie(event.mouse_x, event.mouse_y) = clicks.front();
        clicks.pop_front();
        return true;
    }
};

// What outlives a session
struct FakeSteamVr {
    FakeOverlays overlays;
    int scene_pid = 0;
    int polls_before_quit = -1;  // -1: it never quits
    bool acknowledged = false, closed = false;
    bool lacks_property = false;
};

struct FakeSession final : etvr::OpenVrSession {
    explicit FakeSession(FakeSteamVr& steam) : steam(steam) {}
    ~FakeSession() override { steam.closed = true; }
    FakeSteamVr& steam;

    bool poll_event(etvr::OpenVrEvent& event) override {
        if (steam.polls_before_quit < 0 || steam.acknowledged || steam.polls_before_quit-- > 0) return false;
        event.type = ::vr::VREvent_Quit;
        return true;
    }
    void acknowledge_quit() override { steam.acknowledged = true; }
    std::array<float, 4> projection_raw(::vr::EVREye eye) override {
        return eye == ::vr::Eye_Left ? std::array{-1.5f, 1.25f, -1.0f, 1.0f} : std::array{-1.25f, 1.5f, -1.0f, 1.0f};
    }
    bool hmd_connected() override { return true; }
    std::string hmd_string(::vr::ETrackedDeviceProperty property) override {
        if (property == ::vr::Prop_ModelNumber_String && steam.lacks_property) throw etvr::OpenVrError("TrackedProp_UnknownProperty");
        return property == ::vr::Prop_ModelNumber_String ? "Index" : "lighthouse";
    }
    std::pair<bool, ::vr::ETrackedPropertyError> hmd_bool(::vr::ETrackedDeviceProperty) override { return {true, ::vr::TrackedProp_Success}; }
    std::string property_error_name(::vr::ETrackedPropertyError) override { return "TrackedProp_Success"; }
    std::string runtime_version() override { return "2.18.4"; }
    void identify_application(int, const std::string&) override {}
    bool is_application_installed(const std::string&) override { return false; }
    std::string application_string(const std::string& key, ::vr::EVRApplicationProperty) override {
        if (key == "steam.app.1") {
            throw etvr::OpenVrApplicationError(::vr::VRApplicationError_UnknownApplication, "ApplicationError_UnknownApplication");
        }
        return "Half-Life: Alyx";
    }
    void add_application_manifest(const etvr::paths::fs::path&) override {}
    void remove_application_manifest(const etvr::paths::fs::path&) override {}
    void set_application_auto_launch(const std::string&, bool) override {}
    int scene_process_id() override { return steam.scene_pid; }
    std::string application_key_of(int pid) override { return pid == 4242 ? "steam.app.546560" : pid == 4243 ? "steam.app.1" : ""; }
    etvr::OpenVrOverlays& overlays() override { return steam.overlays; }
};
