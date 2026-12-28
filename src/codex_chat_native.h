#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

#include <optional>

namespace codex {

inline constexpr const char* k_chat_launch_environment = "VNM_CODEX_CHAT_LAUNCH";
inline constexpr const char* k_chat_token_environment = "VNM_CODEX_CHAT_TOKEN";
// No turn is running that could be ended.
inline constexpr const char* k_chat_native_idle = "native_turn_idle";

/// Private provider protocol. The launch binding never leaves the authenticated
/// adapter route. A native thread's holders are independent of terminal focus.
QJsonObject chat_native_error(const QJsonValue& id, const QString& reason);
QString chat_native_id(const QJsonValue& id);
bool chat_native_message_fits(const QByteArray& bytes);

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

} // namespace codex
