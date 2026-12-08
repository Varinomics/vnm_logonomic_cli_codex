#include "codex_accounts.h"
#include "codex_chat.h"
#include "codex_preparation.h"

#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/session_contracts.h>
#include <vnm_filesystem_observation.h>

#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
namespace addon = logonomic::cli_addon;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Json = addon::Json_value;
void require(bool condition, const char* message) { if (!condition) throw std::runtime_error(message); }

struct Context final : addon::Invocation_context
{
    addon::Invoke_request input;
    Json output;
    std::atomic_bool cancelled = false;
    bool succeeded = false;
    bool done = false;
    const addon::Invoke_request& request() const override { return input; }
    bool cancel_requested() const override { return cancelled; }
    bool wait_for_cancel(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); return cancelled; }
    void report_progress(std::uint64_t, std::optional<std::uint64_t>, std::string) override {}
    void succeed(Json value) override { output = std::move(value); succeeded = done = true; }
    void fail(addon::Result_status, std::string reason, std::string) override { output = Json(std::move(reason)); done = true; }
    bool finished() const override { return done; }
};

Json invoke(codex::Chat_provider& provider, std::string operation, Json payload)
{
    Context context;
    context.input = {"test", {"session-chat", 1}, std::move(operation), std::move(payload)};
    auto task = std::async(std::launch::async, [&] { provider.handle(context); });
    if (task.wait_for(8s) != std::future_status::ready) {
        context.cancelled = true;
        task.wait();
        throw std::runtime_error("provider did not complete after a native event or cancellation");
    }
    task.get();
    if (!context.succeeded) throw std::runtime_error("provider failed: " + addon::serialize_json(context.output));
    return context.output;
}

void write(const fs::path& path, const std::string& bytes, bool append = false)
{
    std::ofstream output(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    output << bytes;
    require(bool(output), "fixture write failed");
}

void select_source(const fs::path& root, const fs::path& rollout, const std::string& id)
{
    sqlite3* database = nullptr;
    require(sqlite3_open(addon::path_to_utf8(root / "state_5.sqlite").c_str(), &database) == SQLITE_OK,
        "native fixture store could not open");
    const auto release = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>(database, sqlite3_close);
    require(sqlite3_exec(database, "CREATE TABLE IF NOT EXISTS threads (id TEXT PRIMARY KEY, rollout_path TEXT, history_mode TEXT)",
        nullptr, nullptr, nullptr) == SQLITE_OK, "native fixture table failed");
    sqlite3_stmt* statement = nullptr;
    require(sqlite3_prepare_v2(database, "INSERT OR REPLACE INTO threads VALUES (?1, ?2, 'legacy')",
        -1, &statement, nullptr) == SQLITE_OK, "native fixture insert failed");
    const auto finalize = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>(statement, sqlite3_finalize);
    const auto path = addon::path_to_utf8(rollout);
    require(sqlite3_bind_text(statement, 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(statement, 2, path.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_DONE, "native fixture source selection failed");
}

void apply(std::vector<addon::Session_chat_record>& records, const addon::Session_chat_change& change)
{
    using Kind = addon::Session_chat_change_kind;
    if (change.kind == Kind::RESET) { records.clear(); return; }
    const auto id = change.kind == Kind::UPSERT ? change.record.id : change.id;
    auto found = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == id; });
    if (change.kind == Kind::APPEND_TEXT) {
        require(found != records.end(), "append named an unknown record"); found->text += change.text; return;
    }
    if (found != records.end()) records.erase(found);
    if (change.kind == Kind::REMOVE) return;
    auto after = records.begin();
    if (!change.after_id.empty()) {
        after = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == change.after_id; });
        require(after != records.end(), "upsert ordering named an unknown predecessor"); ++after;
    }
    records.insert(after, change.record);
}
}

int main(int argc, char** argv)
{
    const auto root = fs::temp_directory_path() / ("codex-chat-" + addon::random_nonce_hex());
    fs::create_directories(root / "sessions");
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code error; fs::remove_all(path, error); } } cleanup{root};
    try {
        require(argc == 2, "expected fixture native CLI");
        const std::string native_id = "019933a1-6e43-7102-a520-b3c8294cc763";
        const auto transcript = root / "sessions/rollout.jsonl";
        const auto metadata = "{\"type\":\"session_meta\",\"payload\":{\"id\":\"" + native_id + "\"}}\n";
        const std::string first_turn =
            R"({"type":"event_msg","payload":{"type":"turn_started"}})" "\n"
            R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"**Native question**"}]}})" "\n"
            R"({"type":"response_item","payload":{"type":"message","role":"assistant","phase":"final_answer","content":[{"type":"output_text","text":"Native answer"}]}})" "\n";
        write(transcript, metadata + first_turn);
        select_source(root, transcript, native_id);
        addon::Prepare_request launch;
        launch.launcher = {"codex", addon::k_runner_direct, ""};
        launch.launcher_argv = {argv[1]};
        launch.working_directory = addon::path_to_utf8(root);
        launch.launch_environment.emplace();
        launch.launch_environment->platform_id = addon::host_platform_id();
        for (const auto* name : {"PATH", "SystemRoot", "WINDIR", "TEMP", "TMP", "HOME"})
            if (const auto* value = std::getenv(name)) launch.launch_environment->effective_environment.set(name, Json(value));
        launch.launch_environment->effective_environment.set("CODEX_HOME", Json(addon::path_to_utf8(root)));
        launch.launch_environment->effective_environment.set("CODEX_SQLITE_HOME", Json(addon::path_to_utf8(root)));
        launch.account_context = addon::Account_context{2, codex::profile_account_key(addon::path_to_utf8(root)), addon::path_to_utf8(root)};
        launch.session_chat.emplace();
        Context preparation;
        preparation.input = {"prepare", {"launch-preparation", 3}, "prepare", addon::encode_prepare_request(launch, 3)};
        codex::handle_preparation(preparation);
        const auto patch = addon::decode_launch_patch(preparation.output, nullptr, 3);
        require(preparation.succeeded && patch && patch->session_chat && patch->session_chat->available &&
            !patch->session_wake, "chat-only native preparation failed");
        addon::Session_chat_target target;
        target.provider_session_id = native_id;
        target.working_directory = launch.working_directory;
        target.launcher_argv = *patch->argv;
        target.launch_environment = *launch.launch_environment;
        target.correlation.transition_nonce = std::string(32, 'b');
        target.binding = patch->session_chat->binding;
        auto service = std::make_shared<vnm::filesystem_observation::Service>();
        codex::Chat_provider provider(service);
        const std::string stream(32, 'a');
        const auto opened = addon::decode_session_chat_open_result(invoke(provider, "open",
            addon::encode_session_chat_open_request({target, stream})), nullptr);
        require(opened && opened->available && opened->input_available, "native source did not open for live chat");
        std::string cursor;
        std::vector<addon::Session_chat_record> records;
        const auto observe = [&] {
            const auto batch = addon::decode_session_chat_batch(invoke(provider, "observe",
                addon::encode_session_chat_observe_request({stream, cursor})), nullptr);
            require(batch.has_value(), "invalid live batch");
            cursor = batch->cursor;
            for (const auto& change : batch->changes) apply(records, change);
            return *batch;
        };
        observe();
        require(records.size() == 2 && records.front().text == "**Native question**" && records.back().text == "Native answer",
            "initial live conversation lost native text or order");
        const auto first_id = records.front().id;
        write(transcript,
            R"({"type":"event_msg","payload":{"type":"turn_started"}})" "\n"
            R"({"type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"Second turn"}]}})" "\n"
            R"({"type":"response_item","payload":{"type":"message","role":"assistant","phase":"final_answer","content":[{"type":"output_text","text":"Second answer"}]}})" "\n", true);
        observe();
        require(records.size() == 4 && records.front().id == first_id && records.back().text == "Second answer",
            "native append duplicated or replaced retained history");
        write(transcript, R"({"type":"event_msg","payload":{"type":"thread_rolled_back","num_turns":1}})" "\n", true);
        observe();
        require(records.size() == 2 && records.front().id == first_id && records.back().text == "Native answer",
            "native rollback left stale conversation turns");

        Context waiting;
        waiting.input = {"wait", {"session-chat", 1}, "observe", addon::encode_session_chat_observe_request({stream, cursor})};
        auto task = std::async(std::launch::async, [&] { provider.handle(waiting); });
        invoke(provider, "close", addon::encode_session_chat_close_request({stream}));
        require(task.wait_for(3s) == std::future_status::ready, "close did not release pending native observation");
        task.get();
        require(!waiting.succeeded && service->statistics().subscriptions == 0,
            "closed live stream retained native observation resources");
        const auto refused = addon::decode_session_chat_submit_result(invoke(provider, "submit",
            addon::encode_session_chat_submit_request({stream, std::string(32, 'f'), "Keep this draft"})), nullptr);
        require(refused && refused->disposition == addon::Session_chat_disposition::UNAVAILABLE,
            "closed stream accepted new native input");
        service->shutdown();
        std::cout << "Codex live chat: independent preparation, native append, rollback and close passed\n";
        return 0;
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
