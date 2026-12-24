#pragma once

#include <logonomic_cli_addon/adapter_runtime.h>
#include <logonomic_cli_addon/json.h>

#include <string>
#include <string_view>
#include <vector>

namespace codex {

std::string toml_string(std::string_view value);
std::string toml_array(const std::vector<std::string>& values);
// Codex has these MCP servers, and every other one it knows is off.
bool servers_constrained(
    const logonomic::cli_addon::Json_value& config, const std::vector<std::string>& task_servers);
bool hooks_configuration_conflicts(const std::vector<std::string>& argv, std::size_t prefix_size);
void handle_preparation(logonomic::cli_addon::Invocation_context& context);

} // namespace codex
