#pragma once

#include "codex_launcher.h"

#include <logonomic_cli_addon/session_chat.h>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace codex {

/// Prepares a private relay only for a verified native interactive launch.
/// Failure scopes chat availability; it leaves the original command intact.
logonomic::cli_addon::Session_chat_preparation prepare_chat_launch(
    Verified_launch& launch, const logonomic::cli_addon::Environment& environment,
    const std::string& working_directory, logonomic::cli_addon::Invocation_context& context);

/// The same connection to a relay that begins the conversation itself, without
/// a terminal of Codex. `configuration` holds the options of the app-server,
/// `conversation` is the file that describes the conversation:
/// {command, tools, thread}, the host's server, the tools it may offer, and the
/// parameters of thread/start without them.
logonomic::cli_addon::Session_chat_preparation prepare_confined_chat_launch(
    Verified_launch& launch, const std::vector<std::string>& configuration,
    const std::filesystem::path& conversation);

/// The package recipe stages helpers separately from the adapter entrypoint.
std::string chat_relay_relative_path();
/// Its place in the running package, or nothing when the host does not name it.
std::optional<std::string> chat_relay_path();

} // namespace codex
