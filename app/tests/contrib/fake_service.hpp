// The upload service on a free loopback port, with the rules the client relies on
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "capture_zip.hpp"
#include "contrib/client.hpp"
#include "platform/net.hpp"
#include "platform/sha256.hpp"

class FakeService {
public:
    using Json = etvr::Json;
    struct Seen {
        std::string method, path, token, body;
    };
    struct Submission {
        Json record;
        std::string status = "uploading";
        std::map<int, std::string> chunks;
    };
    struct Answer {
        int status = 200;
        Json body = Json::object();
        std::string location;
    };

    FakeService() {
        config = {{"protocol", 3},
                  {"enabled", true},
                  {"recipients", {capture_test::kRecipient}},
                  {"chunk_bytes", 8192},
                  {"max_bytes", {{"dataset", 131072}, {"issue", 65536}}},
                  {"terms",
                   {{"dataset", {{"version", "dataset-test"}, {"text", "18+ private test notice"}}},
                    {"issue", {{"version", "issue-test"}, {"text", "18+ issue notice"}}}}}};
        thread_ = std::thread([this] {
            while (!stop_)
                if (auto connection = listener_.accept(0.02)) serve(*connection);
        });
    }
    ~FakeService() {
        stop_ = true;
        thread_.join();
    }

    std::string address() const { return "http://127.0.0.1:" + std::to_string(listener_.port()); }
    etvr::contrib::ContributionClient::Options client_options(const etvr::paths::fs::path& directory) const {
        etvr::contrib::ContributionClient::Options options;
        options.service = address();
        options.directory = directory;
        options.recipients = {capture_test::kRecipient};
        options.retry_delay_s = 0.01;
        return options;
    }
    etvr::contrib::Terms terms(const char* kind = "dataset") {
        std::lock_guard lock(mutex);
        return {config["terms"][kind]["version"], config["terms"][kind]["text"]};
    }
    size_t count(const std::string& method, const std::string& path_end) {
        std::lock_guard lock(mutex);
        return static_cast<size_t>(std::count_if(seen.begin(), seen.end(), [&](const Seen& s) {
            return s.method == method && s.path.size() >= path_end.size() &&
                   s.path.compare(s.path.size() - path_end.size(), path_end.size(), path_end) == 0;
        }));
    }

    // Under the lock while the service runs
    std::mutex mutex;
    Json config;
    std::map<std::string, Submission> submissions;
    std::vector<Seen> seen;
    // Answers in place of the service. A status of 0 drops the connection without an answer
    std::function<std::optional<Answer>(const Seen&)> intercept;

private:
    void serve(etvr::net::TcpSocket& socket) {
        try {
            Seen request;
            std::string line;
            size_t length = 0;
            if (!socket.read_line(line, 5)) return;
            const size_t space = line.find(' ');
            request.method = line.substr(0, space);
            request.path = line.substr(space + 1, line.rfind(' ') - space - 1);
            while (socket.read_line(line, 5) && line != "\r") {
                if (line.rfind("Authorization: Bearer ", 0) == 0) request.token = line.substr(22, line.size() - 23);
                if (line.rfind("Content-Length: ", 0) == 0) length = std::stoul(line.substr(16));
            }
            request.body.resize(length);
            if (length && !socket.read_exact(request.body.data(), length, 5)) return;
            std::optional<Answer> answer;
            {
                std::lock_guard lock(mutex);
                seen.push_back(request);
                if (intercept) answer = intercept(request);
                if (!answer) answer = handle(request);
            }
            if (answer->status == 0) return;
            const std::string body = answer->body.dump();
            const std::string location = answer->location.empty() ? "" : "Location: " + answer->location + "\r\n";
            socket.send_all("HTTP/1.1 " + std::to_string(answer->status) + " X\r\nConnection: close\r\n" + location +
                            "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
        } catch (const std::exception&) {  // the client gave up
        }
    }

    Answer handle(const Seen& request) {
        if (request.path == "/v1/config") return {200, config, ""};
        const std::string base = "/v1/submissions";
        if (request.path.rfind(base, 0) != 0) return {404, {}, ""};
        if (request.method == "POST" && request.path == base) {
            const Json record = Json::parse(request.body);
            submissions[record["id"]] = {record, "uploading", {}};
            tokens_[record["id"]] = request.token;
            return {200, {{"status", "uploading"}, {"received", Json::array()}}, ""};
        }
        const std::string id = request.path.substr(base.size() + 1, 32), rest = request.path.substr(base.size() + 33);
        const auto found = submissions.find(id);
        if (found == submissions.end()) return {404, {}, ""};
        if (tokens_[id] != request.token) return {401, {}, ""};
        Submission& submission = found->second;
        if (request.method == "GET") {
            Json received = Json::array();
            for (const auto& [part, data] : submission.chunks) received.push_back({{"part", part}, {"sha256", etvr::sha256_hex(data)}});
            return {200,
                    {{"status", submission.status},
                     {"size", submission.record["size"]},
                     {"sha256", submission.record["sha256"]},
                     {"chunk_bytes", config["chunk_bytes"]},
                     {"received", received}},
                    ""};
        }
        if (request.method == "PUT") {
            const int part = std::stoi(rest.substr(std::string("/chunks/").size()));
            const std::string expected = submission.record["chunks"][static_cast<size_t>(part)];
            if (etvr::sha256_hex(request.body) != expected) return {400, {}, ""};
            submission.chunks[part] = request.body;
            return {};
        }
        if (rest == "/complete") {
            if (submission.chunks.size() != submission.record["chunks"].size()) return {409, {}, ""};
            submission.status = "pending";
        } else if (rest == "/withdraw") {
            submission.status = "withdrawn";
        }
        return {200, {{"status", submission.status}}, ""};
    }

    std::map<std::string, std::string> tokens_;
    etvr::net::TcpListener listener_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};
