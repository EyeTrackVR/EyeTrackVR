#include <fstream>

#include "doctest.h"
#include "osc/avatar.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "vrcft_golden.hpp"

using namespace etvr;
using namespace etvr::vrcft;
using osc_test::parameter;

namespace {

struct VrchatFolder {
    private_files::TempDir home{"etvr-avatar-"};
    paths::fs::path osc = home.path() / (os::kIsWindows ? "AppData/LocalLow/VRChat/VRChat/OSC"
                                                        : ".local/share/Steam/steamapps/compatdata/438100/pfx/drive_c/users/steamuser/"
                                                          "AppData/LocalLow/VRChat/VRChat/OSC");

    void write(const char* user, const std::string& id, const std::string& text) const {
        const paths::fs::path folder = osc / user / "Avatars";
        paths::fs::create_directories(folder);
        std::ofstream(folder / (id + ".json"), std::ios::binary) << "\xEF\xBB\xBF" << text;  // VRChat writes a byte order mark
    }
    std::optional<AvatarInfo> load(const std::string& id) const { return load_avatar_config(id, vrchat_osc_directories(home.path())); }
};

std::string config(const char* id, const char* name, const Json& parameters = Json::array()) {
    return Json{{"id", id}, {"name", name}, {"parameters", parameters}}.dump();
}

Json input(const char* name, const char* type) {
    return {{"name", name}, {"input", {{"address", std::string("/avatar/parameters/") + name}, {"type", type}}}};
}

struct FakeServer final : http::Client {
    int status = 200;
    std::string body;
    std::optional<http::Request> asked;
    http::Response send(const http::Request& request) override {
        asked = request;
        if (status == 0) throw http::Error(http::ErrorKind::Refused, "refused");
        return {status, {}, body};
    }
    std::unique_ptr<http::Stream> open(const http::Request&) override { return nullptr; }
};

}  // namespace

TEST_CASE("an avatar's config file gives its typed inputs") {
    const VrchatFolder vrchat;
    CHECK_FALSE(vrchat.load("avtr_1"));  // no VRChat here
    Json read_only = input("ReadOnly", "Float");
    read_only["output"] = read_only["input"];
    read_only.erase("input");
    vrchat.write("usr_1", "avtr_1",
                 config("avtr_1", "Fox", {input("FT/v2/JawOpen", "Float"), input("v2/EyeLid1", "Bool"), input("Outfit", "Int"), read_only,
                                          input("Weird", "Vector3"), 3}));
    const auto info = vrchat.load("avtr_1");
    REQUIRE(info);
    CHECK(info->id == "avtr_1");
    CHECK(info->name == "Fox");
    CHECK_FALSE(info->full_face_tracking);
    CHECK(info->parameters ==
          std::vector{parameter("FT/v2/JawOpen"), parameter("v2/EyeLid1", ParamType::Bool), parameter("Outfit", ParamType::Int)});
}

TEST_CASE("damaged or misnamed config files are skipped and unsafe ids never looked up") {
    const VrchatFolder vrchat;
    vrchat.write("usr_a", "avtr_1", R"({"id": "avtr_1", "parameters": [)");
    vrchat.write("usr_b", "avtr_1", config("avtr_other", "Other"));
    vrchat.write("someone", "avtr_1", config("avtr_1", "Not a user's"));
    CHECK_FALSE(vrchat.load("avtr_1"));
    vrchat.write("usr_c", "avtr_1", config("avtr_1", "Good"));
    REQUIRE(vrchat.load("avtr_1"));
    CHECK(vrchat.load("avtr_1")->name == "Good");
    // Would be found without the check
    paths::fs::create_directories(vrchat.osc / "usr_c" / "Avatars" / "x");
    vrchat.write("usr_c", "outside", config("x/../outside", "Bad"));
    for (const char* id : {"x/../outside", "avtr_?", "*", "usr_c\\avtr_1", ""}) CHECK_FALSE(vrchat.load(id));
}

TEST_CASE("VRChat's OSCQuery answer gives the id, the parameters in order and the native face flag") {
    const char* text = R"({"CONTENTS": {
        "change": {"FULL_PATH": "/avatar/change", "TYPE": "s", "VALUE": ["avtr_x"]},
        "avatarfullfacetracking": {"VALUE": [true]},
        "parameters": {"FULL_PATH": "/avatar/parameters", "CONTENTS": {
            "v2": {"CONTENTS": {"EyeLid1": {"FULL_PATH": "/avatar/parameters/v2/EyeLid1", "TYPE": "T"}}},
            "FT": {"CONTENTS": {"v2": {"CONTENTS": {"JawOpen": {"FULL_PATH": "/avatar/parameters/FT/v2/JawOpen", "TYPE": "f"}}}}},
            "Outfit": {"FULL_PATH": "/avatar/parameters/Outfit", "TYPE": "i"},
            "Name": {"FULL_PATH": "/avatar/parameters/Name", "TYPE": "s"},
            "Odd": {"FULL_PATH": "/avatar/parameters/Odd", "TYPE": "r"},
            "NoType": {"FULL_PATH": "/avatar/parameters/NoType", "TYPE": ""},
            "NoPath": {"FULL_PATH": 1, "TYPE": "f"}, "Number": 3}}}})";
    FakeServer server;
    server.body = text;
    const auto info = fetch_avatar_oscquery("127.0.0.1", 9123, 0.5, nullptr, server);
    REQUIRE(info);
    CHECK(info->id == "avtr_x");
    CHECK(info->full_face_tracking == true);
    CHECK(info->parameters == std::vector{parameter("v2/EyeLid1", ParamType::Bool), parameter("FT/v2/JawOpen"),
                                          parameter("Outfit", ParamType::Int), parameter("Name", ParamType::String)});
    REQUIRE(server.asked);
    CHECK(server.asked->url == "http://127.0.0.1:9123/avatar");
    CHECK_FALSE(server.asked->use_proxy);  // the server is on this PC
    CHECK(fetch_avatar_id_oscquery("127.0.0.1", 9123, 0.5, nullptr, server) == "avtr_x");
}

TEST_CASE("an answer with JSON that only Python takes keeps every other parameter") {
    FakeServer server;
    server.body = R"({"CONTENTS": {"change": {"VALUE": ["avtr_\"NaN\ud83d\udc41"]}, "parameters": {"CONTENTS": {
        "a": {"FULL_PATH": "/avatar/parameters/Half\ud83d", "TYPE": "f", "VALUE": [NaN, -Infinity, Infinity]},
        "b": {"FULL_PATH": "/avatar/parameters/\udc41\ud83d\u0041", "TYPE": "f"},
        "c": {"FULL_PATH": "/avatar/parameters/JawOpen", "TYPE": "f", "VALUE": [-1.5]}}}}})";
    const auto info = fetch_avatar_oscquery("127.0.0.1", 1, 0.5, nullptr, server);
    REQUIRE(info);
    CHECK(info->id == "avtr_\"NaN\xF0\x9F\x91\x81");
    CHECK(info->parameters == std::vector{parameter("JawOpen")});
}

TEST_CASE("odd answers are an avatar without parameters, no answer is no avatar") {
    FakeServer server;
    for (const char* text : {"[]", R"({"CONTENTS": null})",
                             R"({"CONTENTS": {"change": {"VALUE": []}, "avatarfullfacetracking": {"VALUE": [1]}}})",
                             R"({"CONTENTS": {"change": {"VALUE": [3]}, "parameters": {"CONTENTS": {"x": 3}}}})"}) {
        CAPTURE(text);
        server.body = text;
        const auto info = fetch_avatar_oscquery("127.0.0.1", 1, 0.5, nullptr, server);
        REQUIRE(info);
        CHECK(info->parameters.empty());
        CHECK_FALSE(info->full_face_tracking);
        CHECK(fetch_avatar_id_oscquery("127.0.0.1", 1, 0.5, nullptr, server) == "");
    }
    const auto nothing = [&server] {
        return !fetch_avatar_oscquery("127.0.0.1", 1, 0.5, nullptr, server) &&
               !fetch_avatar_id_oscquery("127.0.0.1", 1, 0.5, nullptr, server);
    };
    server.body = "{not json";
    CHECK(nothing());
    server.body = "{}";
    server.status = 404;
    CHECK(nothing());
    server.status = 0;
    CHECK(nothing());
}
