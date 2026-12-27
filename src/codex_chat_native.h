#pragma once

#include <logonomic_cli_addon/session_chat.h>

#include <QJsonObject>
#include <QString>

#include <cstddef>
#include <optional>

namespace codex {

inline constexpr const char* k_chat_launch_environment = "VNM_CODEX_CHAT_LAUNCH";
inline constexpr const char* k_chat_token_environment = "VNM_CODEX_CHAT_TOKEN";
// No turn is running that could be ended.
inline constexpr const char* k_chat_native_idle = "native_turn_idle";
inline constexpr std::size_t k_chat_native_state_bytes = 8 * 1024 * 1024;
// What a view takes of attachments, in base64. One frame can hold all of a thread.
inline constexpr std::size_t k_chat_native_media_bytes =
    logonomic::cli_addon::k_max_session_chat_resource_bytes / 3 * 4;
inline constexpr std::size_t k_chat_native_frame_bytes = 64 * 1024 * 1024 + k_chat_native_media_bytes;
inline constexpr std::size_t k_chat_native_item_limit = 16384;

/// Private provider protocol. The launch binding never leaves the authenticated
/// adapter route. A native thread's holders are independent of terminal focus.
QJsonObject chat_native_error(const QJsonValue& id, const QString& reason);
QString chat_native_id(const QJsonValue& id);

/// A picture or a sound in a data URL. Codex reads what is in it and leaves the
/// name of the person's file to whoever shows the conversation.
struct Chat_native_media
{
    QString type;
    QString name;
    QString base64;
};

QString chat_native_media_url(const Chat_native_media& media);
std::optional<Chat_native_media> chat_native_media(const QString& url);

/// Codex writes pictures and sound into its items as text. Takes them out of an
/// item and returns how many bytes of it they were.
qsizetype take_chat_native_media(QJsonObject& item);

} // namespace codex
