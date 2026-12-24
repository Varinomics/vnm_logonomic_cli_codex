#include "codex_startup_probe.h"
#include "codex_app_server_probe.h"
#include "codex_preparation.h"
#include "codex_startup_observation.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/sha256.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <set>
#include <system_error>
#include <string_view>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
namespace fs = std::filesystem;
using Json = addon::Json_value;
using Environment = std::vector<std::pair<std::string, std::string>>;
using Clock = std::chrono::steady_clock;

Json object(std::initializer_list<addon::Json_member> members)
{
    return Json(Json::Object(members));
}

std::string text(const Json& value, std::string_view key)
{
    const auto* member = value.find(key);
    return member && member->is_string() ? member->as_string() : std::string{};
}

std::string utf8(const fs::path& path)
{
    const auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

class Private_observer
{
public:
    Private_observer()
    :
        m_receiver("/v1/logs", [this](std::string_view body) { take(body); })
    {}

    bool valid() const { return m_receiver.valid() && !m_failed; }
    std::string endpoint() const { return m_receiver.address() + "/v1/logs"; }
    std::string authorization_environment() const { return "Authorization=Bearer%20" + m_receiver.token(); }
    bool observed(const std::string& id) const { return !m_failed && m_ids.contains(id); }
    void poll() { m_receiver.poll(); }

private:
    void take(std::string_view body)
    {
        const auto ids = conversation_ids(body);
        if (!ids) {
            m_failed = true;
            return;
        }
        for (const auto& id : *ids) {
            if (m_ids.size() == 64 && !m_ids.contains(id)) { m_failed = true; break; }
            m_ids.insert(id);
        }
    }

    Loopback_receiver     m_receiver;
    std::set<std::string> m_ids;
    bool                  m_failed = false;
};

class Private_directory
{
public:
    explicit Private_directory(const Environment& environment)
    {
        std::string temporary;
        for (const auto& [name, value] : environment) {
            if ((name == "TEMP" || name == "TMP" || name == "TMPDIR") && !value.empty()) { temporary = value; break; }
        }
#ifndef _WIN32
        if (temporary.empty()) temporary = "/tmp";
#endif
        if (!addon::path_from_utf8(temporary).is_absolute()) return;
        m_path = addon::path_from_utf8(temporary) / ("logonomic-codex-probe-" + addon::random_nonce_hex());
        std::error_code error;
        if (!fs::create_directory(m_path, error) || error) { m_path.clear(); return; }
#ifndef _WIN32
        fs::permissions(m_path, fs::perms::owner_all, fs::perm_options::replace, error);
        if (error) { fs::remove(m_path, error); m_path.clear(); }
#endif
    }
    ~Private_directory() { if (!m_path.empty()) { std::error_code error; fs::remove_all(m_path, error); } }
    const fs::path& path() const { return m_path; }
private:
    fs::path m_path;
};

} // namespace

bool startup_supported(const Verified_launch& launch, const std::vector<std::string>& configuration,
    const Environment& environment, const std::string& working_directory,
    addon::Invocation_context& context, std::string* error)
{
    const auto deadline = Clock::now() + std::chrono::seconds(12);
    const auto config = ask_app_server(launch, configuration, environment, working_directory,
        {"config/read", object({{"cwd", Json(working_directory)}, {"includeLayers", Json(false)}})}, deadline, context);
    const auto* effective = config ? config->find("config") : nullptr;
    if (!effective || !effective->is_object()) {
        *error = "Codex effective startup configuration could not be inspected.";
        return false;
    }
    const auto* otel = effective->find("otel");
    const auto* exporter = otel ? otel->find("exporter") : nullptr;
    if (exporter && !exporter->is_null() && !(exporter->is_string() && exporter->as_string() == "none")) {
        *error = "Exact Codex resume conflicts with the launcher's existing telemetry log exporter.";
        return false;
    }
    // The proof below is remembered for this effective configuration and this
    // executable chain. The chain is identified as the version probe and the
    // wake binding identify it: by each file's path, size and modification time.
    const auto chain = file_evidence(launch.files);
    if (!chain) { *error = "The Codex executable chain could not be identified."; return false; }
    addon::Sha256 digest;
    digest.update(addon::serialize_json_canonical(*effective));
    digest.update(addon::serialize_json_canonical(*chain));
    const auto key = addon::to_hex(digest.finish());
    static std::mutex cache_mutex;
    static std::set<std::string> supported;
    { std::lock_guard lock(cache_mutex); if (supported.contains(key)) return true; }
    Private_directory directory(environment);
    Private_observer observer;
    if (directory.path().empty() || !observer.valid()) { *error = "Private startup probe storage or observer is unavailable."; return false; }
    Environment probe_environment;
    for (const auto& [name, value] : environment) {
        std::string normalized = name;
#ifdef _WIN32
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) { return c >= 'a' && c <= 'z' ? char(c - 32) : char(c); });
#endif
        if (!normalized.starts_with("OPENAI_") && !normalized.starts_with("LOGONOMIC_") &&
            !normalized.starts_with("VNM_CONTROL") && !normalized.starts_with("OTEL_") && normalized != "CODEX_HOME")
        {
            probe_environment.emplace_back(name, value);
        }
    }
    const std::string root = utf8(directory.path());
    probe_environment.emplace_back("CODEX_HOME", root);
    probe_environment.emplace_back("OTEL_EXPORTER_OTLP_LOGS_HEADERS", observer.authorization_environment());
    const auto created = ask_app_server(launch, {}, probe_environment, root,
        {"thread/start", object({{"cwd", Json(root)}, {"approvalPolicy", Json("never")}, {"sandbox", Json("read-only")}, {"persistExtendedHistory", Json(true)}})}, deadline, context);
    const auto* thread = created ? created->find("thread") : nullptr;
    const std::string id = thread ? text(*thread, "id") : std::string{};
    const auto path = addon::path_from_utf8(thread ? text(*thread, "path") : std::string{}).lexically_normal();
    const auto relative = path.lexically_relative(directory.path());
    if (id.empty() || !path.is_absolute() || relative.empty() || *relative.begin() == "..") { *error = "Codex could not create an isolated startup probe."; return false; }
    std::error_code filesystem_error;
    fs::create_directories(path.parent_path(), filesystem_error);
    std::ofstream history(path, std::ios::binary | std::ios::trunc);
    if (filesystem_error || !history) { *error = "Private probe history could not be written."; return false; }
    // The saved conversation is entirely synthetic; no model turn is requested.
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    std::array<char, 32> time_buffer{};
    std::strftime(time_buffer.data(), time_buffer.size(), "%Y-%m-%dT%H:%M:%S.000Z", &utc);
    const std::string timestamp = time_buffer.data();
    const auto metadata = object({{"id", Json(id)}, {"timestamp", Json(timestamp)}, {"cwd", Json(root)},
        {"originator", Json("codex")}, {"cli_version", Json("startup-probe")}, {"source", Json("cli")},
        {"model_provider", Json("openai")}, {"base_instructions", object({{"text", Json("Private startup probe; no turn is requested.")}})}});
    const auto message = object({{"type", Json("message")}, {"role", Json("user")},
        {"content", Json(Json::Array{object({{"type", Json("input_text")}, {"text", Json("Private saved probe history.")}})})}});
    history << addon::serialize_json(object({{"timestamp", Json(timestamp)}, {"type", Json("session_meta")}, {"payload", metadata}})) << '\n';
    history << addon::serialize_json(object({{"timestamp", Json(timestamp)}, {"type", Json("response_item")}, {"payload", message}})) << '\n';
    history.close();
    if (!history) { *error = "Private probe history could not be written."; return false; }
    const std::vector<std::string> arguments{"-c", "otel.exporter={otlp-http={endpoint=" + toml_string(observer.endpoint()) + ",protocol=\"json\"}}", "-c", "otel.log_user_prompt=false"};
    const auto resumed = ask_app_server(launch, arguments, probe_environment, root,
        {"thread/resume", object({{"threadId", Json(id)}, {"cwd", Json(root)}})}, deadline, context, {},
        [&observer, &id] { observer.poll(); return observer.observed(id); });
    const auto* resumed_thread = resumed ? resumed->find("thread") : nullptr;
    if (!resumed_thread || text(*resumed_thread, "id") != id || !observer.observed(id)) {
        *error = "Installed Codex did not confirm private startup-observer support before the probe deadline.";
        return false;
    }
    // The proof belongs to the chain that ran the probe. A chain replaced
    // meanwhile is neither remembered nor launched on it.
    if (file_evidence(launch.files) != chain) { *error = "The Codex executable chain could not be identified."; return false; }
    std::lock_guard lock(cache_mutex);
    if (supported.size() >= 64) supported.clear();
    supported.insert(key);
    return true;
}

} // namespace codex
