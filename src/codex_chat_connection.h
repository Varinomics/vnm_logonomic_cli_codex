#pragma once

#include <logonomic_cli_addon/adapter_runtime.h>

#include <QJsonObject>

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace codex {

struct chat_native_reply_t
{
    std::optional<QJsonObject> result;
    std::string reason;
    bool dispatched = false;
    bool rejected = false;
};

/// One private authenticated connection to the already-running native relay.
/// Socket and registration notifications live on its Qt thread; no transcript
/// data, repeated file reads, or native process creation occurs here.
class Chat_connection
{
public:
    using Event_handler = std::function<void(const QJsonObject&)>;
    using Reply_handler = std::function<void(chat_native_reply_t)>;

    Chat_connection(const logonomic::cli_addon::Json_value& binding, Event_handler event);
    ~Chat_connection();
    Chat_connection(const Chat_connection&) = delete;
    Chat_connection& operator=(const Chat_connection&) = delete;

    bool ready(logonomic::cli_addon::Invocation_context& context);
    chat_native_reply_t call(logonomic::cli_addon::Invocation_context& context,
        std::string method, QJsonObject parameters);
    void call_async(std::string method, QJsonObject parameters, Reply_handler reply);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace codex
