#include "codex_chat_native.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <QUrl>
#include <QWebSocket>

namespace codex {

QJsonObject chat_native_error(const QJsonValue& id, const QString& reason)
{
    return {{"id", id}, {"error", QJsonObject{{"code", -32000}, {"message", reason}}}};
}

QString chat_native_id(const QJsonValue& id)
{
    if (!id.isString() && !id.isDouble()) return {};
    return QString::fromUtf8(QJsonDocument(QJsonArray{id}).toJson(QJsonDocument::Compact));
}

bool chat_native_message_fits(const QByteArray& bytes)
{
    return static_cast<quint64>(bytes.size()) <= QWebSocket::maxIncomingMessageSize();
}

QString chat_native_media_url(const Chat_native_media& media)
{
    const auto name = media.name.isEmpty()
        ? QString{}
        : ";name=" + QString::fromLatin1(QUrl::toPercentEncoding(media.name));
    return "data:" + media.type + name + ";base64," + media.base64;
}

std::optional<Chat_native_media> chat_native_media(const QString& url)
{
    const auto comma = url.indexOf(',');
    if (!url.startsWith("data:") || comma < 0) return {};
    auto parts = url.sliced(5, comma - 5).split(';');
    if (parts.size() < 2 || parts.takeLast() != "base64") return {};
    Chat_native_media media{parts.takeFirst(), {}, url.sliced(comma + 1)};
    for (const auto& part : parts) {
        if (part.startsWith("name=")) media.name = QUrl::fromPercentEncoding(part.sliced(5).toLatin1());
    }
    return media;
}

} // namespace codex
