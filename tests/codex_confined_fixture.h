#pragma once

#include <optional>

/// Stands for a Codex in a confined conversation and for the server of its
/// host. Returns nothing when this process is neither.
///
/// CODEX_FIXTURE_CONFINED makes a process such a Codex and names what is
/// different with it: "nothing", "own-tool", "own-provider-tool",
/// "tools-in-conversation", "not-isolated" or "signed-out".
/// "--fixture-host-server" makes it the server.
std::optional<int> codex_confined_fixture(int argc, char** argv);
