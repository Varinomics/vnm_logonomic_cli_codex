#include "codex_chat_launch.h"

#include "codex_chat_native.h"
#include "codex_jsonl.h"
#include "codex_preparation.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/package_source.h>

#include <QDir>
#include <QFileInfo>
#include <QProcessEnvironment>

#include <algorithm>
#include <set>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
using Json = addon::Json_value;

struct backend_options_t
{
    std::vector<std::string> arguments;
    Json initial_overrides = Json::object();
};

std::optional<backend_options_t> backend_options(const Verified_launch& launch)
{
    backend_options_t result;
    result.arguments.assign(launch.argv.begin(), launch.argv.begin() + launch.prefix_size);
    std::vector<std::string> permission_configuration;
    bool bypass = false;
    const std::set<std::string> configuration{"-c", "--config", "--enable", "--disable"};
    const std::set<std::string> values{"-m", "--model", "--local-provider", "-i", "--image", "--add-dir",
        "-s", "--sandbox", "-a", "--ask-for-approval"};
    for (std::size_t index = launch.prefix_size; index < launch.argv.size(); ++index) {
        const auto& argument = launch.argv[index];
        const auto equal = argument.find('=');
        auto option = argument.substr(0, equal);
        const bool compact_permission = argument.size() > 2 && argument[0] == '-' &&
            (argument[1] == 's' || argument[1] == 'a') && argument[2] != '=';
        if (compact_permission) option = argument.substr(0, 2);
        if (configuration.contains(option) || values.contains(option)) {
            std::string value;
            if (compact_permission) value = argument.substr(2);
            else
            if (equal != std::string::npos) value = argument.substr(equal + 1);
            else {
                if (++index == launch.argv.size()) return {};
                value = launch.argv[index];
            }
            if (value.empty()) return {};
            if (configuration.contains(option)) {
                result.arguments.insert(result.arguments.end(), {option, value});
            }
            else
            if (option == "-s" || option == "--sandbox" || option == "-a" || option == "--ask-for-approval") {
                const bool sandbox = option == "-s" || option == "--sandbox";
                permission_configuration.insert(permission_configuration.end(),
                    {"-c", std::string(sandbox ? "sandbox_mode=" : "approval_policy=") + toml_string(value)});
                result.initial_overrides.set(sandbox ? "sandbox" : "approvalPolicy", Json(value));
            }
            else
            if (option == "--add-dir") {
                // Remote TUI deliberately omits local runtime roots. Do not lose
                // an explicit directory grant by silently changing launch mode.
                return {};
            }
            continue;
        }
        if (argument.starts_with("-c") && !argument.starts_with("--") && argument.size() > 2) {
            result.arguments.push_back(argument);
        }
        else
        if (argument == "--yolo" || argument == "--dangerously-bypass-approvals-and-sandbox") {
            bypass = true;
        }
        else
        if (argument == "--search") result.arguments.insert(result.arguments.end(), {"-c", "web_search=\"live\""});
        else
        if (argument != "--no-alt-screen" && argument != "--oss") return {};
    }
    if (bypass) {
        permission_configuration.insert(permission_configuration.end(),
            {"-c", "approval_policy=\"never\"", "-c", "sandbox_mode=\"danger-full-access\""});
        result.initial_overrides.set("approvalPolicy", Json("never"));
        result.initial_overrides.set("sandbox", Json("danger-full-access"));
    }
    result.arguments.insert(result.arguments.end(), permission_configuration.begin(), permission_configuration.end());
    result.arguments.insert(result.arguments.end(), {"app-server", "--listen", "stdio://"});
    return result;
}

} // namespace

std::string chat_relay_relative_path()
{
#ifdef _WIN32
    return "helpers/codex_chat_relay.exe";
#else
    return "helpers/codex_chat_relay";
#endif
}

addon::Session_chat_preparation prepare_chat_launch(
    Verified_launch& launch, const addon::Environment& environment,
    const std::string& working_directory, addon::Invocation_context& context)
{
    const auto unavailable = [](const char* reason) {
        return addon::Session_chat_preparation{false, Json::object(), reason};
    };
    const auto scratch = QProcessEnvironment::systemEnvironment().value("LOGONOMIC_ADDON_SCRATCH_DIR");
    if (scratch.isEmpty() || !QFileInfo(scratch).isAbsolute() || !QFileInfo(scratch).isDir()) {
        return unavailable("native_chat_scratch_unavailable");
    }
    const auto options = backend_options(launch);
    if (!options) return unavailable("native_chat_launcher_unsupported");
    std::vector<std::string> command(launch.argv.begin(), launch.argv.begin() + launch.prefix_size);
    command.push_back("--help");
    const auto help = probe_cli_options(command, environment, working_directory, context);
    if (!help || help->output.find("--remote ") == std::string::npos ||
        help->output.find("--remote-auth-token-env") == std::string::npos)
    {
        return unavailable("native_remote_transport_unavailable");
    }
    command.pop_back();
    command.insert(command.end(), {"app-server", "--help"});
    const auto server = probe_cli_options(command, environment, working_directory, context);
    if (!server || server->output.find("--listen") == std::string::npos) {
        return unavailable("native_app_server_unavailable");
    }
    const auto nonce = addon::random_nonce_hex();
    const auto token = addon::random_nonce_hex() + addon::random_nonce_hex();
    const auto registration = QDir(scratch).filePath(QString::fromStdString("codex-chat-" + nonce + ".json")).toUtf8();
    auto binding = Json::object();
    binding.set("schema", Json(2));
    binding.set("nonce", Json(nonce));
    binding.set("token", Json(token));
    binding.set("registration", Json(std::string(registration.constData(), registration.size())));
    auto plan = binding;
    plan.set("prefix_size", Json(static_cast<std::int64_t>(launch.prefix_size)));
    auto backend = Json::array();
    for (const auto& argument : options->arguments) backend.push_back(Json(argument));
    plan.set("backend", std::move(backend));
    plan.set("initial_overrides", options->initial_overrides);
    const auto serialized = addon::serialize_json(plan);
    if (serialized.size() > addon::k_max_session_chat_binding_bytes) {
        return unavailable("native_chat_launch_too_large");
    }
    std::erase_if(launch.environment, [](const auto& entry) {
        return entry.first == k_chat_launch_environment || entry.first == k_chat_token_environment;
    });
    launch.environment.emplace_back(k_chat_launch_environment, serialized);
    return {true, std::move(binding), {}};
}

} // namespace codex
