#pragma once

#include <logonomic_cli_addon/conversation_export.h>
#include <logonomic_cli_addon/session_contracts.h>

#include <functional>
#include <filesystem>
#include <memory>
#include <optional>

namespace codex {

// The finite exporter and live reader use the same native branch projection.
// Live acquisition retains it between exact source-change notifications.
class Conversation_projection
{
public:
    Conversation_projection(std::string session_id, std::optional<std::string> history_mode);
    ~Conversation_projection();
    Conversation_projection(const Conversation_projection&) = delete;
    Conversation_projection& operator=(const Conversation_projection&) = delete;

    bool append(const logonomic::cli_addon::Json_value& row,
        logonomic::cli_addon::Contract_failure* failure);
    void reset();
    const std::vector<logonomic::cli_addon::Conversation_message>& messages() const;
    const std::vector<std::string>& message_ids() const;
    bool identity_seen() const;
    bool content_understood() const;
    bool events_seen() const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

logonomic::cli_addon::Resume_inspect_result inspect_resume(
    const logonomic::cli_addon::Resume_inspect_request& request,
    const std::function<bool()>& cancelled);

std::optional<logonomic::cli_addon::Conversation_export_result> export_conversation(
    const logonomic::cli_addon::Conversation_export_request& request,
    const std::function<bool()>& cancelled,
    logonomic::cli_addon::Contract_failure* failure);

} // namespace codex
