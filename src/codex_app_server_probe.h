#pragma once

#include "codex_launcher.h"

#include <logonomic_cli_addon/adapter_runtime.h>
#include <logonomic_cli_addon/json.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace codex {

/// Takes the JSON that a private Codex posts to this computer. It answers only
/// requests for its path that carry its token as their bearer.
class Loopback_receiver
{
public:
    using Take_body = std::function<void(std::string_view)>;

    Loopback_receiver(std::string path, Take_body take_body);
    ~Loopback_receiver();

    bool valid() const;
    /// "http://127.0.0.1:port", without the path.
    const std::string& address() const;
    const std::string& token() const;
    void poll();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

struct App_server_request
{
    std::string                         method;
    logonomic::cli_addon::Json_value    parameters;
};

/// The request that comes after this answer, or none.
using Follow_up = std::function<std::optional<App_server_request>(const logonomic::cli_addon::Json_value& answer)>;

/// Asks an app-server that is started for this alone and returns its last
/// answer. With `finished` the app-server runs until that holds as well; it is
/// asked over and over.
std::optional<logonomic::cli_addon::Json_value> ask_app_server(
    const Verified_launch&                      launch,
    const std::vector<std::string>&             configuration,
    const logonomic::cli_addon::Environment&    environment,
    const std::string&                          working_directory,
    App_server_request                          request,
    std::chrono::steady_clock::time_point       deadline,
    logonomic::cli_addon::Invocation_context&   context,
    const Follow_up&                            follow_up = {},
    const std::function<bool()>&                finished = {});

} // namespace codex
