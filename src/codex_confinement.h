#pragma once

#include <logonomic_cli_addon/adapter_runtime.h>
#include <logonomic_cli_addon/launch_preparation.h>

namespace codex {

// The launch of a Codex that can use the host's tools alone, with the person's
// sign-in and model, or a patch that refuses it and says why.
logonomic::cli_addon::Launch_patch prepare_confined_launch(
    const logonomic::cli_addon::Prepare_request& request, logonomic::cli_addon::Invocation_context& context);

} // namespace codex
