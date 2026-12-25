#include "codex_accounts.h"
#include "codex_chat.h"
#include "codex_chat_launch.h"
#include "codex_chat_native.h"
#include "codex_preparation.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/launch_preparation.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/session_contracts.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>

namespace {

namespace addon = logonomic::cli_addon;
using Json = addon::Json_value;
using namespace std::chrono_literals;
constexpr const char* k_first = "019933a1-6e43-7102-a520-b3c8294cc763";
constexpr const char* k_second = "019933a1-6e43-7102-a520-b3c8294cc764";

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

Json json(const char* text)
{
    const auto value = addon::parse_json(text, {}, nullptr);
    require(value.has_value(), "invalid fixture JSON");
    return *value;
}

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
    context.input = {"test", {"session-chat", 2}, std::move(operation), std::move(payload)};
    auto task = std::async(std::launch::async, [&] { provider.handle(context); });
    QElapsedTimer timer;
    timer.start();
    while (task.wait_for(1ms) != std::future_status::ready && timer.elapsed() < 8000) QCoreApplication::processEvents();
    if (task.wait_for(0ms) != std::future_status::ready) {
        context.cancelled = true;
        task.wait();
        throw std::runtime_error("provider did not complete after a native event or cancellation");
    }
    task.get();
    if (!context.succeeded) throw std::runtime_error("provider failed: " + addon::serialize_json(context.output));
    return context.output;
}

void terminal_line(QProcess& relay, const QByteArray& expected)
{
    QByteArray received;
    QElapsedTimer timer;
    timer.start();
    while (!received.contains(expected) && timer.elapsed() < 8000) {
        received += relay.readAllStandardOutput();
        if (received.contains(expected)) return;
        relay.waitForReadyRead(100);
        QCoreApplication::processEvents();
    }
    if (!received.contains(expected)) throw std::runtime_error("native terminal signal missing: " + expected.toStdString() +
        " stderr=" + relay.readAllStandardError().toStdString());
}

struct View
{
    std::string stream;
    std::string cursor;
    std::vector<addon::Session_chat_record> records;
    std::map<std::string, addon::Session_chat_pending_request> requests;
    std::string input_reason;
    bool history_complete = false;
    std::optional<addon::Session_chat_history_coverage> history_coverage;
    std::optional<bool> working;

    void observe(codex::Chat_provider& provider)
    {
        const auto batch = addon::decode_session_chat_batch(invoke(provider, "observe",
            addon::encode_session_chat_observe_request({stream, cursor})), nullptr);
        require(batch.has_value(), "invalid rich batch");
        cursor = batch->cursor;
        input_reason = batch->input_reason;
        history_complete = batch->history_complete;
        history_coverage = batch->history_coverage;
        working = batch->working;
        using Kind = addon::Session_chat_change_kind;
        for (const auto& change : batch->changes) {
            if (change.kind == Kind::RESET) { records.clear(); requests.clear(); continue; }
            if (change.kind == Kind::REQUEST_UPSERT) { requests[change.request.id] = change.request; continue; }
            if (change.kind == Kind::REQUEST_REMOVE) { requests.erase(change.id); continue; }
            const auto id = change.kind == Kind::UPSERT ? change.record.id : change.id;
            auto found = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == id; });
            if (change.kind == Kind::APPEND_TEXT) {
                require(found != records.end(), "append named an unknown record");
                found->text += change.text;
                found->revision = change.revision;
                continue;
            }
            if (found != records.end()) records.erase(found);
            if (change.kind == Kind::REMOVE) continue;
            auto after = records.begin();
            if (!change.after_id.empty()) {
                after = std::find_if(records.begin(), records.end(), [&](const auto& record) { return record.id == change.after_id; });
                require(after != records.end(), "native block ordering lost its predecessor");
                ++after;
            }
            records.insert(after, change.record);
        }
    }

    std::optional<addon::Session_chat_record> widget() const
    {
        for (const auto& record : records) {
            if (!record.widget) continue;
            const auto* names = record.widget->data.find("action_names");
            if (names && names->is_array() && names->as_array().size() == 2) return record;
        }
        return {};
    }
};

addon::Session_chat_mutation_result mutation(codex::Chat_provider& provider, const char* operation, Json request)
{
    const auto result = addon::decode_session_chat_mutation_result(invoke(provider, operation, std::move(request)), nullptr);
    require(result.has_value(), "invalid mutation receipt");
    return *result;
}

void verify_response_lifetime(const QString& executable, const QStringList& arguments,
    QProcessEnvironment environment, const addon::Session_chat_target& target,
    const QString& directory, const QString& scenario)
{
    QProcess relay;
    const auto log = directory + "/native-" + scenario + ".jsonl";
    environment.insert("CODEX_FIXTURE_RICH_SCENARIO", scenario);
    environment.insert("CODEX_FIXTURE_RICH_LOG", log);
    relay.setProcessEnvironment(environment);
    relay.setWorkingDirectory(directory);
    try {
        relay.start(executable, arguments);
        require(relay.waitForStarted(5000), "response-lifetime fixture did not start");
        terminal_line(relay, QByteArray("ready:") + k_first);
        codex::Chat_provider provider;
        View view{std::string(32, '4'), {}, {}, {}, {}, {}};
        const auto opened = addon::decode_session_chat_open_result(invoke(provider, "open",
            addon::encode_session_chat_open_request({target, view.stream, k_first})), nullptr);
        require(opened && opened->available, "response-lifetime conversation did not open");
        const addon::Session_chat_submit_request submit{view.stream, std::string(32, '5'),
            {{addon::Session_chat_input_kind::TEXT, "Question", {}, {}}}};
        require(mutation(provider, "submit", addon::encode_session_chat_submit_request(submit)).disposition ==
            addon::Session_chat_disposition::ACCEPTED, "native turn acknowledgement was lost");
        const std::size_t count = scenario == "withdraw" || scenario == "runtime" ? 1 : 2;
        while (view.requests.size() != count) view.observe(provider);
        require(!view.working, "a host that did not ask for the activity was told of it");
        const auto pending = std::find_if(view.requests.begin(), view.requests.end(), [](const auto& entry) {
            return entry.second.message_id == "command-approval-rich";
        });
        require(pending != view.requests.end(), "native pending response identity missing");
        addon::Session_chat_respond_request response{view.stream, std::string(32, '6'),
            pending->second.id, pending->second.revision, addon::Session_chat_response_kind::ANSWER,
            json(R"({"decision":"accept"})")};
        if (scenario == "withdraw") {
            relay.write("withdraw\n"); relay.waitForBytesWritten(1000);
            terminal_line(relay, "withdrawal:ready");
        }
        const auto receipt = mutation(provider, "respond", addon::encode_session_chat_respond_request(response));
        require(receipt.disposition == addon::Session_chat_disposition::UNCERTAIN &&
            receipt.reason == "native_dispatch_uncertain" && !receipt.receipt,
            "unacknowledged native response was reported as accepted or rejected");
        const auto replay = mutation(provider, "respond", addon::encode_session_chat_respond_request(response));
        require(addon::serialize_json(addon::encode_session_chat_mutation_result(replay)) ==
            addon::serialize_json(addon::encode_session_chat_mutation_result(receipt)),
            "authority retirement changed the retained uncertain receipt");
        if (scenario == "withdraw") {
            while (view.requests.contains(response.request_id)) view.observe(provider);
        }
        response.operation_id = std::string(32, '7');
        require(mutation(provider, "respond", addon::encode_session_chat_respond_request(response)).disposition ==
            addon::Session_chat_disposition::UNAVAILABLE, "retired rich request accepted a fresh operation ID");
        if (scenario != "withdraw" && scenario != "runtime") {
            relay.write("answer-pending\n"); relay.waitForBytesWritten(1000);
            terminal_line(relay, "terminal:checked");
        }
        invoke(provider, "close", addon::encode_session_chat_close_request({view.stream}));
        if (relay.state() != QProcess::NotRunning) {
            relay.write("quit\n"); relay.waitForBytesWritten(1000);
            require(relay.waitForFinished(6000), "response-lifetime relay did not stop");
        }
        QFile evidence(log);
        require(evidence.open(QIODevice::ReadOnly), "response-lifetime native log missing");
        int rich_responses = 0, terminal_responses = 0;
        bool rich_consumed = false, terminal_consumed = false;
        for (const auto& line : evidence.readAll().split('\n')) {
            const auto row = QJsonDocument::fromJson(line).object();
            if (row.value("id") == "approval-rich") {
                ++rich_responses;
                rich_consumed = row.value("nativeCallbackConsumed").toBool();
            }
            if (row.value("id") == "approval-terminal") {
                ++terminal_responses;
                terminal_consumed = row.value("nativeCallbackConsumed").toBool();
            }
        }
        const bool terminal_live = scenario == "account" || scenario == "capacity" || scenario == "projection";
        require(rich_responses == 1 && rich_consumed == (scenario != "withdraw"),
            "native consumed/withdrawn response ordering or operation replay was not preserved");
        require(terminal_responses == (terminal_live ? 1 : 0) && terminal_consumed == terminal_live,
            "rich invalidation lost a live terminal callback or forwarded a retired/duplicate response");
    }
    catch (const std::exception& error) {
        relay.write("quit\n"); relay.closeWriteChannel();
        if (!relay.waitForFinished(3000)) { relay.kill(); relay.waitForFinished(2000); }
        throw std::runtime_error(scenario.toStdString() + ": " + error.what());
    }
}

// Of a long conversation Codex gives the end. The view has all it will get then.
void verify_partial_history(const QString& executable, const QStringList& arguments,
    QProcessEnvironment environment, const addon::Session_chat_target& target, const QString& directory)
{
    QProcess relay;
    struct Stop { QProcess& relay; ~Stop() { relay.kill(); relay.waitForFinished(2000); } } stop{relay};
    environment.insert("CODEX_FIXTURE_RICH_LOG", directory + "/native-resumed.jsonl");
    relay.setProcessEnvironment(environment);
    relay.setWorkingDirectory(directory);
    relay.start(executable, arguments);
    require(relay.waitForStarted(5000), "the relay of a resumed conversation did not start");
    terminal_line(relay, QByteArray("ready:") + k_first);
    relay.write("resume\n");
    terminal_line(relay, QByteArray("ready:") + k_second);
    codex::Chat_provider provider;
    View view{.stream = std::string(32, '4')};
    const auto opened = addon::decode_session_chat_open_result(invoke(provider, "open",
        addon::encode_session_chat_open_request({target, view.stream, k_second})), nullptr);
    require(opened && opened->available, "a resumed conversation did not open");
    while (view.records.empty()) view.observe(provider);
    require(view.history_coverage == addon::Session_chat_history_coverage::RETAINED_WINDOW,
        "the end of a conversation is said to be the whole");
    require(view.history_complete, "a view waits for a history that does not come");
}

// What a host asks for that has two tools and wants no others. The person's
// profile is one of this test.
addon::Prepare_request confined_request(
    const std::string& program, const std::filesystem::path& root, const char* what_is_different)
{
    const auto profile = root / "profile";
    for (const auto* name : {"profile", "work", "program", "conversation"}) {
        std::filesystem::create_directories(root / name);
    }
    std::ofstream(profile / "config.toml") <<
        "model_provider = \"workshop\"\n"
        "[model_providers.workshop]\n"
        "name = \"Workshop\"\n"
        "base_url = \"https://models.example/v1\"\n"
        "env_key = \"WORKSHOP_KEY\"\n";
    addon::Prepare_request request;
    request.launcher          = {"codex", addon::k_runner_direct, ""};
    request.launcher_argv     = {program};
    request.working_directory = addon::path_to_utf8(root / "work");
    request.title_instruction = "You help in a workshop's program.";
    request.session_chat.emplace();
    request.launch_environment.emplace();
    request.launch_environment->platform_id = addon::host_platform_id();
    auto& environment = request.launch_environment->effective_environment;
    const auto own = QProcessEnvironment::systemEnvironment();
    for (const auto* name : {"PATH", "SystemRoot", "WINDIR", "TEMP", "TMP"}) {
        if (own.contains(name)) environment.set(name, Json(own.value(name).toStdString()));
    }
    environment.set("CODEX_HOME",             Json(addon::path_to_utf8(profile)));
    environment.set("CODEX_FIXTURE_CONFINED", Json(what_is_different));
    auto& confinement = request.tool_confinement.emplace();
    confinement.private_directory      = addon::path_to_utf8(root / "program");
    confinement.conversation_directory = addon::path_to_utf8(root / "conversation");
    confinement.server = {"workshop", {program, "--fixture-host-server"}, {"find_parts", "propose-order"}};
    return request;
}

addon::Launch_patch confined_patch(const addon::Prepare_request& request)
{
    Context preparation;
    preparation.input = {"prepare", {"launch-preparation", 3}, "prepare", addon::encode_prepare_request(request, 3)};
    codex::handle_preparation(preparation);
    require(preparation.succeeded, "a confined launch is answered with a patch");
    const auto patch = addon::decode_launch_patch(preparation.output, nullptr, 3);
    addon::Contract_failure failure;
    require(patch && patch->tool_confinement, "the patch does not say whether the program is confined");
    if (patch->tool_confinement->enforced &&
        (!addon::validate_launch_patch(*patch, {}, {}, &failure) ||
            !addon::validate_tool_confinement_acknowledgment(request.tool_confinement, *patch, &failure)))
    {
        throw std::runtime_error("the confined launch violates its contract: " + failure.detail);
    }
    return *patch;
}

void verify_confined_preparation(const std::string& program, const std::filesystem::path& root)
{
    const auto refusal = [&](const addon::Prepare_request& request) {
        const auto patch = confined_patch(request);
        require(!patch.tool_confinement->enforced && !patch.disposition->prepared && !patch.argv,
            "a launch that is not confined was prepared");
        return patch.tool_confinement->reason;
    };
    const auto request = confined_request(program, root, "nothing");
    const auto patch   = confined_patch(request);
    require(patch.tool_confinement->enforced && patch.disposition->prepared && patch.session_chat->available,
        "a Codex that offers a model the tools of the host alone is confined");
    require(patch.tool_confinement->tool_names == request.tool_confinement->server.tools,
        "the records of the conversation name the tools as their server does");
    require(patch.tool_confinement->environment_names.front() == "WORKSHOP_KEY",
        "the variable that holds the person's key is not named");
    const auto profile = root / "profile";
    require(std::ranges::find(patch.set, std::pair<std::string, std::string>{
            "CODEX_HOME", addon::path_to_utf8(profile)}) != patch.set.end(),
        "a confined Codex does not get the person's profile");
    require(std::distance(std::filesystem::directory_iterator(profile), {}) == 1,
        "the preparation left something in the person's profile");
    require(confined_patch(confined_request(program, root, "tools-in-conversation")).tool_confinement->enforced,
        "Codex may offer the tools in the conversation");

    const std::string unavailable = addon::reason::k_tool_confinement_unavailable;
    require(refusal(confined_request(program, root, "own-tool")) == unavailable &&
        refusal(confined_request(program, root, "own-provider-tool")) == unavailable,
        "a Codex that offers a tool of its own is not confined");
    require(refusal(confined_request(program, root, "not-isolated")) ==
        addon::reason::k_tool_confinement_capability_missing,
        "a Codex without such conversations is not told apart");
    auto changed = request;
    changed.launcher.script_body = "codex --search";
    changed.launcher_argv.push_back("--search");
    require(refusal(changed) == addon::reason::k_tool_confinement_launcher_refused,
        "options of the command could open what the launch closes");
    changed = request;
    changed.launch_environment->effective_environment.set("CODEX_HOME", Json(addon::path_to_utf8(root / "nobody")));
    require(refusal(changed) == addon::reason::k_sign_in_required, "without a profile nobody has signed in");
}

// A confined Codex and its conversation, if there is one.
class Confined_codex
{
public:
    QProcess             relay;
    codex::Chat_provider provider;
    // Why there is no conversation.
    std::string          refusal;

    Confined_codex(const std::string& program, const std::filesystem::path& root, const char* what_is_different)
    {
        const auto request = confined_request(program, root, what_is_different);
        const auto patch   = confined_patch(request);
        require(patch.tool_confinement->enforced, "the confined launch was not prepared");
        QProcessEnvironment environment;
        for (const auto& [name, value] : request.launch_environment->effective_environment.as_object()) {
            environment.insert(QString::fromStdString(name), QString::fromStdString(value.as_string()));
        }
        for (const auto& [name, value] : patch.set) {
            environment.insert(QString::fromStdString(name), QString::fromStdString(value));
        }
        QStringList arguments;
        for (const auto& argument : *patch.argv) arguments.push_back(QString::fromStdString(argument));
        relay.setProcessEnvironment(environment);
        relay.setWorkingDirectory(QString::fromStdString(request.working_directory));
        m_target.provider_session_id          = "chat";
        m_target.working_directory            = request.working_directory;
        m_target.launcher_argv                = *patch.argv;
        m_target.launch_environment           = *request.launch_environment;
        m_target.correlation.transition_nonce = std::string(32, 'b');
        m_target.binding                      = patch.session_chat->binding;
        relay.start(arguments.front(), arguments.mid(1));
        require(relay.waitForStarted(5000), "the confined relay did not start");
    }

    ~Confined_codex()
    {
        relay.kill();
        relay.waitForFinished(2000);
    }

    bool begins()
    {
        addon::Session_chat_list_result list;
        QElapsedTimer timer;
        timer.start();
        while (list.candidates.empty() && refusal.empty()) {
            if (timer.elapsed() >= 8000) throw std::runtime_error("the confined conversation did not begin");
            list = addon::decode_session_chat_list_result(invoke(provider, "list",
                addon::encode_session_chat_list_request({m_target, {}, 32})), nullptr).value();
            if (list.reason == addon::reason::k_sign_in_required) refusal = list.reason;
        }
        if (refusal.empty()) m_conversation = list.candidates.front().id;
        return refusal.empty();
    }

    View open(char stream)
    {
        View view{.stream = std::string(32, stream)};
        const auto opened = addon::decode_session_chat_open_result(invoke(provider, "open",
            addon::encode_session_chat_open_request({m_target, view.stream, m_conversation})), nullptr);
        require(opened && opened->available, "the confined conversation did not open");
        view.input_reason = opened->input_reason;
        return view;
    }

    void submit(const View& view, const std::string& message)
    {
        const addon::Session_chat_submit_request submit{view.stream, std::string(32, '1'),
            {{addon::Session_chat_input_kind::TEXT, message, {}, {}}}, {}};
        require(mutation(provider, "submit", addon::encode_session_chat_submit_request(submit)).disposition ==
            addon::Session_chat_disposition::ACCEPTED, "the confined conversation took no message");
    }

private:
    addon::Session_chat_target m_target;
    std::string                m_conversation;
};

bool shows(const View& view, const char* role, const std::string& text)
{
    return std::ranges::any_of(view.records,
        [&](const auto& record) { return record.role == role && record.text == text; });
}

// One conversation, in which the message makes the model do something. Returns
// why it takes no more input; then there is no answer of the model.
std::string confined_conversation(const std::string& program, const std::filesystem::path& root,
    const char* what_is_different, const std::string& message, const std::string& expected_answer)
{
    Confined_codex codex(program, root, what_is_different);
    if (!codex.begins()) return codex.refusal;
    auto view = codex.open('9');
    codex.submit(view, message);
    while (view.input_reason.empty() && (expected_answer.empty() || !shows(view, "assistant", expected_answer))) {
        view.observe(codex.provider);
    }
    if (!view.input_reason.empty()) {
        require(codex.relay.waitForFinished(6000), "Codex went on after it used another tool");
    }
    return view.input_reason;
}

// Why an answer failed is part of the conversation: a view that is opened
// afterwards, as after a lost one, has it as well.
void verify_failed_answers(const std::string& program, const std::filesystem::path& root)
{
    {
        Confined_codex codex(program, root, "nothing");
        require(codex.begins(), "the confined conversation did not begin");
        auto view = codex.open('9');
        codex.submit(view, "Fail");
        while (!shows(view, "system", "The model is not there.")) view.observe(codex.provider);
        auto later = codex.open('8');
        while (!later.history_complete) later.observe(codex.provider);
        require(shows(later, "system", "The model is not there.") && later.input_reason.empty(),
            "a view that opens after an answer failed does not say so");
    }
    Confined_codex codex(program, root, "nothing");
    require(codex.begins(), "the confined conversation did not begin");
    auto view = codex.open('9');
    codex.submit(view, "Fail for the key");
    while (view.input_reason.empty()) view.observe(codex.provider);
    auto later = codex.open('8');
    require(view.input_reason == addon::reason::k_sign_in_required && later.input_reason == view.input_reason,
        "a view that opens after the key was refused takes messages");
    while (!later.history_complete) later.observe(codex.provider);
    require(later.input_reason == view.input_reason, "a view forgets that the key was refused");
}

void verify_confined_conversations(const std::string& program, const std::filesystem::path& root)
{
    require(confined_conversation(program, root, "nothing", "Use a tool of the host",
            "find_parts: brake disc is on shelf 7").empty(),
        "a tool of the host ended the conversation");
    for (const auto* message : {"Call another tool", "Run a command", "Ask for a command"}) {
        if (confined_conversation(program, root, "nothing", message, {}) !=
            addon::reason::k_tool_confinement_violated)
        {
            throw std::runtime_error(std::string("the conversation went on after: ") + message);
        }
    }
    require(confined_conversation(program, root, "signed-out", "Hello", {}) == addon::reason::k_sign_in_required,
        "nobody has signed in, and the conversation does not say so");
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    QTemporaryDir root;
    QProcess relay;
    try {
        require(argc == 3 && root.isValid(), "expected actual package directory and fixture native CLI");
        const auto package = std::filesystem::absolute(addon::path_from_utf8(argv[1]));
        const auto helper = package / addon::path_from_utf8(codex::chat_relay_relative_path());
        require(std::filesystem::is_regular_file(helper), "declared native relay is absent from the actual package");
        require(std::filesystem::is_directory(package / "helpers"), "native hook helper directory is absent");
        const auto log = root.filePath("native.jsonl");
        qputenv("LOGONOMIC_ADDON_SCRATCH_DIR", root.path().toUtf8());
        qputenv("CODEX_FIXTURE_RICH_CHAT", "1");
        qputenv("CODEX_FIXTURE_RICH_LOG", log.toUtf8());
        qputenv("CODEX_FIXTURE_VERSION", "0.172.0-alpha.2");
        addon::Prepare_request launch;
        launch.launcher = {"codex", addon::k_runner_direct, ""};
        launch.launcher_argv = {argv[2]};
        launch.working_directory = root.path().toStdString();
        launch.launch_environment.emplace();
        launch.launch_environment->platform_id = addon::host_platform_id();
        const auto environment = QProcessEnvironment::systemEnvironment();
        for (const auto* name : {"PATH", "SystemRoot", "WINDIR", "TEMP", "TMP", "HOME",
                "CODEX_FIXTURE_RICH_CHAT", "CODEX_FIXTURE_RICH_LOG", "CODEX_FIXTURE_VERSION"}) {
            if (environment.contains(name)) launch.launch_environment->effective_environment.set(
                name, Json(environment.value(name).toStdString()));
        }
        launch.launch_environment->effective_environment.set("CODEX_HOME", Json(root.path().toStdString()));
        launch.account_context = addon::Account_context{2, codex::profile_account_key(root.path().toStdString()), root.path().toStdString()};
        launch.session_chat.emplace();
        for (const auto& package_root : {QByteArray{}, QByteArray("relative-package")}) {
            qputenv("LOGONOMIC_ADDON_PACKAGE_ROOT", package_root);
            Context unavailable;
            unavailable.input = {"prepare", {"launch-preparation", 3}, "prepare",
                addon::encode_prepare_request(launch, 3)};
            codex::handle_preparation(unavailable);
            require(!unavailable.succeeded && unavailable.output == Json("native_chat_package_unavailable"),
                "native chat launch requires the adapter's absolute custody root");
        }
        qputenv("LOGONOMIC_ADDON_PACKAGE_ROOT", QByteArray::fromStdString(addon::path_to_utf8(package)));
        Context preparation;
        preparation.input = {"prepare", {"launch-preparation", 3}, "prepare", addon::encode_prepare_request(launch, 3)};
        codex::handle_preparation(preparation);
        const auto patch = addon::decode_launch_patch(preparation.output, nullptr, 3);
        require(preparation.succeeded && patch && patch->session_chat && patch->session_chat->available && patch->argv,
            "production chat-only launch preparation failed");
        addon::Contract_failure failure;
        if (!addon::validate_launch_patch(*patch, {}, {}, &failure)) {
            throw std::runtime_error("prepared relay launch violates the SDK contract: " + failure.detail);
        }
        require(patch->argv->front() == addon::path_to_utf8(helper),
            "interactive preparation does not use the exact custodied helper executable");
        addon::Resume_prepare_request resume;
        resume.context.launcher = launch.launcher;
        resume.context.launcher_argv = launch.launcher_argv;
        resume.context.working_directory = launch.working_directory;
        resume.context.launch_environment = launch.launch_environment;
        resume.context.account_context = launch.account_context;
        resume.context.session_chat = launch.session_chat;
        resume.resume_record.set("provider_session_id", Json(k_first));
        resume.startup_observer = addon::Startup_observer_offer{1, "http-json-post", "http://127.0.0.1:32871/events",
            "Bearer " + std::string(64, 'd'), "prepared-identity"};
        Context resume_preparation;
        resume_preparation.input = {"resume", {"interactive-resume", 2}, "prepare_resume",
            addon::encode_resume_prepare_request(resume, 2)};
        codex::handle_preparation(resume_preparation);
        const auto resumed = addon::decode_resume_prepare_result(resume_preparation.output, nullptr, 2);
        require(resume_preparation.succeeded && resumed && resumed->patch.session_chat &&
            resumed->patch.session_chat->available && resumed->process.executable == codex::chat_relay_relative_path() &&
            resumed->process.argv.back() == k_first &&
            std::filesystem::is_regular_file(package / addon::path_from_utf8(resumed->process.executable.path)),
            "resume preparation does not retain its exact identity and installed native helper");
        auto native_environment = QProcessEnvironment::systemEnvironment();
        native_environment.remove("CODEX_FIXTURE_RICH_SCENARIO");
        for (const auto& [name, value] : patch->set) native_environment.insert(QString::fromStdString(name), QString::fromStdString(value));
        QStringList arguments;
        for (std::size_t index = 1; index < patch->argv->size(); ++index) arguments.push_back(QString::fromStdString((*patch->argv)[index]));
        relay.setProcessEnvironment(native_environment);
        relay.setWorkingDirectory(root.path());
        relay.start(QString::fromStdString(patch->argv->front()), arguments);
        require(relay.waitForStarted(5000), "packaged relay did not start");
        terminal_line(relay, QByteArray("ready:") + k_first);

        codex::Chat_provider provider;
        addon::Session_chat_target target;
        target.provider_session_id = k_first;
        target.working_directory = launch.working_directory;
        target.launcher_argv = *patch->argv;
        target.launch_environment = *launch.launch_environment;
        target.correlation.transition_nonce = std::string(32, 'b');
        target.binding = patch->session_chat->binding;
        const auto candidates = addon::decode_session_chat_list_result(invoke(provider, "list",
            addon::encode_session_chat_list_request({target, {}, 32})), nullptr);
        require(candidates && candidates->available && candidates->candidates.size() == 1 && candidates->candidates.front().id == k_first,
            "candidate list did not reflect the live native runtime");
        View view{std::string(32, 'a'), {}, {}, {}, {}, {}};
        const auto opened = addon::decode_session_chat_open_result(invoke(provider, "open",
            addon::encode_session_chat_open_request({target, view.stream, k_first, true})), nullptr);
        require(opened && opened->available && opened->conversation_id == k_first && opened->input_available,
            "explicit live conversation did not open");
        while (!view.widget()) view.observe(provider);
        require(view.working == false, "Codex is said to work without a turn");
        require(view.records.front().text == "**Native question**" && view.records[1].text == "Native answer",
            "snapshot lost native order or Markdown");
        require(view.history_coverage == addon::Session_chat_history_coverage::COMPLETE,
            "a conversation that began in this launch is said to have an earlier part");
        const auto widget_record = *view.widget();
        const auto widget = *widget_record.widget;
        const auto html = addon::decode_session_chat_read_resource_result(invoke(provider, "read_resource",
            addon::encode_session_chat_read_resource_request({view.stream, widget.resource.id, widget.resource.version, 0, 32768})), nullptr);
        require(html && html->available && html->bytes.find("Calendar") != std::string::npos, "native app resource lost opaque read authority");
        View second{std::string(32, '7'), {}, {}, {}, {}, {}};
        const auto second_opened = addon::decode_session_chat_open_result(invoke(provider, "open",
            addon::encode_session_chat_open_request({target, second.stream, k_first, true})), nullptr);
        require(second_opened && second_opened->available, "a second view of the conversation did not open");
        while (!second.widget()) second.observe(provider);
        require(second.widget()->widget->resource.version == widget.resource.version,
            "the same content has another version in another view");
        invoke(provider, "close", addon::encode_session_chat_close_request({second.stream}));
        addon::Session_chat_app_action_request action;
        action.stream_id = view.stream; action.operation_id = std::string(32, 'c');
        action.message_id = widget_record.message_id; action.record_id = widget_record.id;
        action.widget_id = widget.id; action.tool_call_id = widget.tool_call_id;
        action.resource_id = widget.resource.id; action.resource_version = widget.resource.version;
        action.name = "calendar_change";
        action.arguments = json(R"({"count":2,"confirmed":true,"tags":["one","two"]})");
        const auto changed = mutation(provider, "app_action", addon::encode_session_chat_app_action_request(action));
        require(changed.disposition == addon::Session_chat_disposition::ACCEPTED &&
            changed.data.find("structuredContent") && changed.data.find("structuredContent")->find("link_id") &&
            changed.data.find("structuredContent")->find("link_id")->as_string() == "link-original",
            "hosted action did not lock native explicit account selection");
        action.operation_id = std::string(32, 'd');
        action.arguments.set("link_id", Json("link-other"));
        require(mutation(provider, "app_action", addon::encode_session_chat_app_action_request(action)).disposition ==
            addon::Session_chat_disposition::REJECTED, "widget changed the originating account");

        addon::Session_chat_submit_request submit{view.stream, std::string(32, 'e'),
            {{addon::Session_chat_input_kind::TEXT, "Question", {}, {}}}};
        require(mutation(provider, "submit", addon::encode_session_chat_submit_request(submit)).disposition ==
            addon::Session_chat_disposition::ACCEPTED, "native turn did not accept rich input");
        while (view.requests.size() != 2) view.observe(provider);
        require(view.working == true && view.input_reason.empty(),
            "a running turn is not reported, or keeps the person from writing");
        View later{std::string(32, '6'), {}, {}, {}, {}, {}, {}};
        invoke(provider, "open", addon::encode_session_chat_open_request({target, later.stream, k_first, true}));
        later.observe(provider);
        require(later.working == true, "a view that opens during a turn does not learn of it");
        invoke(provider, "close", addon::encode_session_chat_close_request({later.stream}));
        require(std::any_of(view.records.begin(), view.records.end(), [](const auto& record) {
            return record.message_id == "message-stream" && record.text.find("```mermaid\nflowchart TD\nA --> B") != std::string::npos &&
                record.state == addon::Session_chat_record_state::COMPLETED;
        }), "native deltas lost a typed block, Unicode, Markdown or completion");
        addon::Session_chat_pending_request approval, form;
        for (const auto& [id, request] : view.requests) {
            if (request.kind == addon::Session_chat_request_kind::APPROVAL) approval = request;
            else form = request;
        }
        relay.write("answer\n");
        relay.waitForBytesWritten(1000);
        terminal_line(relay, "resolved:approval-original");
        while (view.requests.contains(approval.id)) view.observe(provider);
        const auto stale = mutation(provider, "respond", addon::encode_session_chat_respond_request({view.stream, std::string(32, 'f'),
            approval.id, approval.revision, addon::Session_chat_response_kind::ANSWER, json(R"({"decision":"decline"})")}));
        require(stale.disposition != addon::Session_chat_disposition::ACCEPTED, "stale rich approval won after terminal resolution");
        const addon::Session_chat_respond_request form_response{view.stream, std::string(32, '1'),
            form.id, form.revision, addon::Session_chat_response_kind::ANSWER, json(R"({"count":2,"confirmed":true,"tags":["one","two"]})")};
        const auto answer = mutation(provider, "respond", addon::encode_session_chat_respond_request(form_response));
        require(answer.disposition == addon::Session_chat_disposition::UNCERTAIN,
            "native resolution without an answer acknowledgement was promoted to acceptance");
        require(mutation(provider, "respond", addon::encode_session_chat_respond_request(form_response)).disposition ==
            addon::Session_chat_disposition::UNCERTAIN, "form response replay lost its uncertain receipt");
        while (!view.requests.empty()) view.observe(provider);

        submit.operation_id = std::string(32, '7'); submit.inputs.front().text = "At the last moment";
        require(mutation(provider, "submit", addon::encode_session_chat_submit_request(submit)).disposition ==
            addon::Session_chat_disposition::ACCEPTED, "a message was refused because its turn had just ended");
        while (view.working == true) view.observe(provider);
        submit.operation_id = std::string(32, '8'); submit.inputs.front().text = "Reject";
        const auto refused_input = addon::encode_session_chat_submit_request(submit);
        require(mutation(provider, "submit", refused_input).disposition == addon::Session_chat_disposition::REJECTED &&
            mutation(provider, "submit", refused_input).disposition == addon::Session_chat_disposition::REJECTED,
            "definitive native rejection was not retained separately from uncertain dispatch");

        relay.write("switch\n"); relay.waitForBytesWritten(1000);
        terminal_line(relay, QByteArray("ready:") + k_second);
        submit.operation_id = std::string(32, '2'); submit.inputs.front().text = "Still first";
        require(mutation(provider, "submit", addon::encode_session_chat_submit_request(submit)).disposition ==
            addon::Session_chat_disposition::ACCEPTED, "terminal navigation revoked the retained rich conversation");
        invoke(provider, "close", addon::encode_session_chat_close_request({view.stream}));
        const auto cold = addon::decode_session_chat_open_result(invoke(provider, "open",
            addon::encode_session_chat_open_request({target, std::string(32, '3'), "saved-only"})), nullptr);
        require(cold && !cold->available, "rich open cold-resumed a saved conversation");
        relay.write("quit\n"); relay.waitForBytesWritten(1000);
        require(relay.waitForFinished(6000), "native terminal exit did not stop the owning relay");

        QFile log_file(log);
        require(log_file.open(QIODevice::ReadOnly), "native protocol evidence missing");
        int forms = 0, approvals = 0, tool_calls = 0, resumes = 0, final_releases = 0, rejected_inputs = 0;
        bool retained_submit = false;
        QSet<qint64> pids;
        for (const auto& line : log_file.readAll().split('\n')) {
            const auto row = QJsonDocument::fromJson(line).object();
            if (row.isEmpty()) continue;
            pids.insert(row.value("nativePid").toInteger());
            const auto method = row.value("method").toString();
            const auto parameters = row.value("params").toObject();
            resumes += method == "thread/resume";
            tool_calls += method == "mcpServer/tool/call";
            final_releases += method == "thread/unsubscribe" && parameters.value("threadId") == k_first;
            rejected_inputs += parameters.value("clientUserMessageId").toString() == QString(32, '8');
            if (method == "turn/start" && parameters.value("clientUserMessageId").toString().toStdString() == submit.operation_id)
                retained_submit = parameters.value("threadId") == k_first;
            if (row.value("id") == "approval-original") ++approvals;
            if (row.value("id") == "form-original") {
                ++forms;
                require(row.value("nativeCallbackConsumed").toBool(), "native form callback did not consume the typed answer");
                const auto content = row.value("result").toObject().value("content").toObject();
                require(content.value("count").isDouble() && content.value("confirmed").isBool() && content.value("tags").isArray(),
                    "native form response converted typed values to text");
            }
        }
        require(pids.size() == 1 && resumes == 0 && retained_submit && final_releases == 1 &&
            forms == 1 && approvals == 1 && tool_calls == 1 && rejected_inputs == 1,
            "shared runtime, loaded-only selection, holder release or first-response arbitration failed");
        const auto confined = addon::path_from_utf8(root.path().toStdString()) / "confined";
        verify_confined_preparation(argv[2], confined);
        verify_confined_conversations(argv[2], confined);
        verify_failed_answers(argv[2], confined);
        verify_partial_history(QString::fromStdString(addon::path_to_utf8(helper)), arguments,
            native_environment, target, root.path());
        for (const auto* scenario : {"withdraw", "account", "projection", "capacity", "revert", "close", "runtime"}) {
            verify_response_lifetime(QString::fromStdString(addon::path_to_utf8(helper)), arguments,
                native_environment, target, root.path(), scenario);
        }
        std::cout << "Codex protocol fixture: installed launch, selected thread, typed blocks/forms, scoped widgets, confined tools, response lifetimes and shutdown passed\n";
        return 0;
    }
    catch (const std::exception& error) {
        relay.write("quit\n"); relay.closeWriteChannel();
        if (!relay.waitForFinished(3000)) { relay.kill(); relay.waitForFinished(2000); }
        std::cerr << error.what() << '\n';
        return 1;
    }
}
