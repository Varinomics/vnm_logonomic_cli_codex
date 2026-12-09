#pragma once

#include "codex_launcher.h"

#include <logonomic_cli_addon/session_chat.h>

namespace codex {

/// Prepares a private relay only for a verified native interactive launch.
/// Failure scopes chat availability; it leaves the original command intact.
logonomic::cli_addon::Session_chat_preparation prepare_chat_launch(
    Verified_launch& launch, const logonomic::cli_addon::Environment& environment,
    const std::string& working_directory, logonomic::cli_addon::Invocation_context& context);

/// The package recipe stages helpers separately from the adapter entrypoint.
std::string chat_relay_relative_path();

} // namespace codex
