#include "codex_confinement.h"

#include "codex_accounts.h"
#include "codex_app_server_probe.h"
#include "codex_chat_launch.h"
#include "codex_launcher.h"
#include "codex_preparation.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/launcher_utilities.h>
#include <logonomic_cli_addon/limits.h>
#include <logonomic_cli_addon/package_source.h>

#include <toml++/toml.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
namespace fs    = std::filesystem;
using Json      = addon::Json_value;

// Shows this process that a request comes from the Codex it has started.
constexpr const char* k_offer_token_environment = "VNM_CODEX_OFFER_TOKEN";

// Codex takes a sign-in from these by itself, and what a server needs to know
// with it.
constexpr const char* k_sign_in_variables[] = {
    "CODEX_ACCESS_TOKEN", "CODEX_CA_CERTIFICATE", "OPENAI_ORGANIZATION", "OPENAI_PROJECT",
    "AWS_ACCESS_KEY_ID", "AWS_BEARER_TOKEN_BEDROCK", "AWS_CONFIG_FILE", "AWS_DEFAULT_REGION", "AWS_PROFILE",
    "AWS_REGION", "AWS_SECRET_ACCESS_KEY", "AWS_SESSION_TOKEN", "AWS_SHARED_CREDENTIALS_FILE"};

Json object_of(std::initializer_list<std::pair<std::string, Json>> members)
{
    auto result = Json::object();
    for (const auto& [name, value] : members) result.set(name, value);
    return result;
}

Json strings(const std::vector<std::string>& values)
{
    auto result = Json::array();
    for (const auto& value : values) result.push_back(Json(value));
    return result;
}

void write(const fs::path& file, const Json& content)
{
    std::ofstream output(file, std::ios::binary);
    output << addon::serialize_json(content);
    output.close();
    if (!output) throw std::runtime_error("run_directory_unwritable");
}

// What Codex writes while it runs, and a home for the time before the
// conversation, in which Codex finds nothing of the person's.
struct directories_t
{
    fs::path state;
    fs::path temporary;
    fs::path empty_home;
};

directories_t make_directories(const fs::path& run)
{
    directories_t result{run / "codex", run / "temporary", run / "home"};
    for (const auto& directory : {result.state, result.temporary, result.empty_home}) {
        fs::create_directories(directory);
    }
    return result;
}

// A configuration that Codex cannot read keeps it from starting, and Codex says
// that itself.
toml::table persons_configuration(const fs::path& profile)
{
    std::ifstream input(profile / "config.toml", std::ios::binary);
    try {
        return toml::parse(std::string{std::istreambuf_iterator<char>(input), {}});
    }
    catch (const toml::parse_error&) {
        return {};
    }
}

// The variables that can hold a sign-in of the person, those first that the
// configuration names.
std::vector<std::string> sign_in_variables(const toml::table& configuration)
{
    std::vector<std::string> result;
    const auto add = [&result](const std::string& name) {
        if (addon::is_valid_environment_name(name) && !addon::is_reserved_environment_name(name) &&
            std::ranges::find(result, name) == result.end() &&
            result.size() < addon::k_max_confined_environment_names)
        {
            result.push_back(name);
        }
    };
    if (const auto* const providers = configuration["model_providers"].as_table()) {
        for (const auto& [id, value] : *providers) {
            const toml::node_view<const toml::node> provider(value);
            add(provider["env_key"].value_or(std::string{}));
            if (const auto* const headers = provider["env_http_headers"].as_table()) {
                for (const auto& [header, name] : *headers) add(name.value_or(std::string{}));
            }
        }
    }
    for (const auto* name : k_sign_in_variables) add(name);
    return result;
}

// Codex's own kind of conversation for a client that supplies every tool. It is
// not stored, and Codex leaves the person's hooks, MCP servers, plug-ins,
// skills, instructions and memories out of it. The relay adds the tools.
Json isolated_thread(const addon::Prepare_request& request)
{
    return object_of({
        {"cwd",                   Json(request.working_directory)},
        {"ephemeral",             Json(true)},
        {"isolatedDynamicTools",  Json(true)},
        {"environments",          Json::array()},
        {"baseInstructions",      Json(request.title_instruction)},
        {"developerInstructions", Json("")},
    });
}

// Settings that a conversation alone cannot make.
std::vector<std::string> confined_settings(const directories_t& directories)
{
    const auto state = toml_string(addon::path_to_utf8(directories.state));
    return {
        // The host's server bounds its results. Codex would cut a long one in
        // the middle, and knows no way to leave that out but a high limit.
        "-c", "tool_output_token_limit=" + std::to_string(std::numeric_limits<std::int32_t>::max()),
        // A start of Codex brings its own plug-ins and skills in the person's
        // profile up to date, the plug-ins from the internet, and asks its
        // maker which of its functions to switch on.
        "-c", "features.plugins=false",
        "-c", "features.statsig_gates=false",
        "-c", "skills.bundled.enabled=false",
        // The person's own telemetry could hold what is said, and so do
        // Codex's database and its log.
        "-c", "sqlite_home=" + state,
        "-c", "log_dir=" + state,
        "-c", "analytics.enabled=false",
        "-c", "otel.exporter=\"none\"",
        "-c", "otel.trace_exporter=\"none\"",
        "-c", "otel.metrics_exporter=\"none\"",
    };
}

// The names of the tools in a message for a model, without a name for what is
// not a function. For some models Codex puts the tools into the conversation
// instead, in the namespace of all functions.
std::vector<std::string> offered_tools(const Json& message)
{
    std::vector<std::string> result;
    const auto text = [](const Json& tool, const char* member) {
        const auto* const value = tool.find(member);
        return value && value->is_string() ? value->as_string() : std::string{};
    };
    const auto add = [&](const auto& self, const Json* tools) -> void {
        if (!tools || !tools->is_array()) {
            return;
        }
        for (const auto& tool : tools->as_array()) {
            if (text(tool, "type") == "namespace" && text(tool, "name") == "functions") {
                self(self, tool.find("tools"));
            }
            else {
                result.push_back(text(tool, "type") == "function" ? text(tool, "name") : std::string{});
            }
        }
    };
    add(add, message.find("tools"));
    if (const auto* const input = message.find("input"); input && input->is_array()) {
        for (const auto& entry : input->as_array()) {
            if (text(entry, "type") == "additional_tools") add(add, entry.find("tools"));
        }
    }
    return result;
}

// Why this Codex cannot hold such a conversation, or null. It has to offer a
// model the tools of the host and no other. It says what it offers in a message
// for the model, which goes to this process instead of a provider.
const char* refusal_of_program(
    const Verified_launch& launch, std::vector<std::string> configuration, addon::Environment environment,
    Json thread, const toml::table& persons, const addon::Prepare_request& request, addon::Invocation_context& context)
{
    const auto                 unavailable = addon::reason::k_tool_confinement_unavailable;
    std::optional<std::string> message;
    bool                       isolated = true;
    Loopback_receiver          provider("/v1/responses", [&message](std::string_view body) { message = body; });
    if (!provider.valid()) {
        return unavailable;
    }
    addon::set_environment(environment, k_offer_token_environment, provider.token());
    // A proxy is on the way to the real provider.
    addon::set_environment(environment, "NO_PROXY", "127.0.0.1");
    configuration.insert(configuration.end(), {
        "-c", "model_provider=\"offer\"",
        "-c", "model_providers.offer={name=\"offer\",base_url=" + toml_string(provider.address() + "/v1") +
            ",env_key=" + toml_string(k_offer_token_environment) + "}"});
    if (const auto model = persons["model"].value<std::string>()) {
        configuration.insert(configuration.end(), {"-c", "model=" + toml_string(*model)});
    }
    auto names = request.tool_confinement->server.tools;
    auto tools = Json::array();
    for (const auto& name : names) {
        tools.push_back(object_of({
            {"type",        Json("function")},
            {"name",        Json(name)},
            {"description", Json("")},
            {"inputSchema", object_of({{"type", Json("object")}, {"properties", Json::object()}})},
        }));
    }
    thread.set("dynamicTools", std::move(tools));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(
        std::min<std::int64_t>(context.request().deadline_ms, addon::limits::k_launch_prepare_deadline_ms));
    const auto ask_model = [&isolated](const Json& answer) -> std::optional<App_server_request> {
        const auto* const started = answer.find("thread");
        if (!started) {
            return std::nullopt;   // the answer to the message
        }
        const auto* const kept = answer.find("isolatedDynamicTools");
        isolated = kept && *kept == Json(true);
        if (!isolated) {
            return std::nullopt;
        }
        auto input = Json::array();
        input.push_back(object_of({{"type", Json("text")}, {"text", Json("Hello")}}));
        return App_server_request{"turn/start",
            object_of({{"threadId", *started->find("id")}, {"input", std::move(input)}})};
    };
    const auto asked = ask_app_server(launch, configuration, environment, request.working_directory,
        {"thread/start", std::move(thread)}, deadline, context, ask_model,
        [&] { provider.poll(); return message.has_value() || !isolated; });
    if (!isolated) {
        return addon::reason::k_tool_confinement_capability_missing;
    }
    const auto offer = asked && message ? addon::parse_json(*message, {}, nullptr) : std::nullopt;
    if (!offer) {
        return unavailable;
    }
    auto offered = offered_tools(*offer);
    std::ranges::sort(offered);
    std::ranges::sort(names);
    return offered == names ? nullptr : unavailable;
}

// What every answer to a confined launch says.
addon::Launch_patch basic_patch(const addon::Prepare_request& request)
{
    addon::Launch_patch patch;
    patch.profile_storage = request.profile_storage;
    // A confined program reads its first message and every other one from the chat.
    if (request.session_wake) {
        patch.session_wake = addon::Session_wake_preparation{false, Json::object(), "wake_launcher_unsupported"};
    }
    return patch;
}

addon::Launch_patch refused(const addon::Prepare_request& request, const char* reason)
{
    auto patch = basic_patch(request);
    patch.disposition      = addon::Launch_disposition{false, false, false};
    patch.tool_confinement = addon::Tool_confinement_acknowledgment{false, reason, {}, {}};
    if (request.session_chat) {
        patch.session_chat = addon::Session_chat_preparation{false, Json::object(), reason};
    }
    return patch;
}

} // namespace

addon::Launch_patch prepare_confined_launch(const addon::Prepare_request& request, addon::Invocation_context& context)
{
    const auto& confinement = *request.tool_confinement;
    const auto& server      = confinement.server;
    const auto  unavailable = addon::reason::k_tool_confinement_unavailable;

    const auto command = addon::literal_argv(request.launcher.script_body);
    if (command.size() != 1 || addon::base_name(command.front()) != "codex") {
        return refused(request, addon::reason::k_tool_confinement_launcher_refused);
    }
    // The relay writes down what is said, because Codex stores nothing.
    const auto      record = addon::path_from_utf8(confinement.conversation_directory) / "conversation.jsonl";
    std::error_code missing;
    if (confinement.continue_conversation && !fs::is_regular_file(record, missing)) {
        return refused(request, addon::reason::k_conversation_unavailable);
    }
    // Such a conversation exists in the chat alone.
    const auto relay = chat_relay_path();
    if (!request.launch_environment || !request.session_chat || !relay) {
        return refused(request, unavailable);
    }

    const auto profile = configured_profile_directory(*request.launch_environment, native_home_fallback());
    if (!fs::is_directory(profile, missing)) {
        return refused(request, addon::reason::k_sign_in_required);
    }

    // Codex uses the person's profile, and renews the sign-in there as always,
    // but not before the conversation begins.
    fs::create_directories(record.parent_path());
    const auto directories = make_directories(addon::path_from_utf8(confinement.run_directory));
    auto       environment = addon::environment_pairs(request.launch_environment->effective_environment);
    for (const auto* name : {"CODEX_HOME", "HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA"}) {
        addon::set_environment(environment, name, addon::path_to_utf8(directories.empty_home));
    }
    auto patch = basic_patch(request);
    // The person's own variable can name the profile, and Codex would not get it.
    patch.set.emplace_back("CODEX_HOME", addon::path_to_utf8(profile));
    for (const auto* name : {"TEMP", "TMP", "TMPDIR"}) {
        patch.set.emplace_back(name, addon::path_to_utf8(directories.temporary));
        addon::set_environment(environment, name, patch.set.back().second);
    }
    auto effective_environment = Json::object();
    for (const auto& [name, value] : environment) effective_environment.set(name, Json(value));
    auto launch = verified_launch(request.launcher, request.launcher_argv, effective_environment,
        request.working_directory, false, context);
    if (!launch || launch->argv.size() != launch->prefix_size) {
        return refused(request, unavailable);
    }

    const auto persons  = persons_configuration(profile);
    const auto settings = confined_settings(directories);
    const auto thread   = isolated_thread(request);
    if (const auto* const reason = refusal_of_program(
        *launch, settings, environment, thread, persons, request, context))
    {
        return refused(request, reason);
    }
    const auto conversation = directories.state / "conversation.json";
    write(conversation, object_of({
        {"command",   strings(server.command)},
        {"tools",     strings(server.tools)},
        {"thread",    thread},
        {"record",    Json(addon::path_to_utf8(record))},
        {"continues", Json(confinement.continue_conversation)},
    }));
    patch.session_chat = prepare_confined_chat_launch(*launch, settings, conversation);
    if (!patch.session_chat->available) {
        return refused(request, unavailable);
    }
    patch.set.insert(patch.set.end(), launch->environment.begin(), launch->environment.end());
    patch.argv = std::move(launch->argv);
    patch.argv->insert(patch.argv->begin(), *relay);
    patch.disposition      = addon::Launch_disposition{true, false, false};
    // The records of a conversation name a tool as its server does.
    patch.tool_confinement = addon::Tool_confinement_acknowledgment{true, {}, server.tools, sign_in_variables(persons)};
    return patch;
}

} // namespace codex
