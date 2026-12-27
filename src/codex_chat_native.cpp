#include "codex_chat_native.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <QUrl>

namespace codex {
namespace {

qsizetype take_media(QJsonObject& owner, const QString& field)
{
    auto parts = owner.value(field).toArray();
    qsizetype bytes = 0;
    for (auto part : parts) {
        auto content      = part.toObject();
        const auto before = bytes;
        for (const auto* name : {"data", "url", "imageUrl", "audioUrl"}) {
            const auto value = content.value(name).toString();
            if (value.isEmpty() || (qstrcmp(name, "data") != 0 && !value.startsWith("data:"))) continue;
            bytes += value.size();
            content.remove(name);
        }
        if (bytes != before) part = content;
    }
    if (bytes != 0) owner.insert(field, parts);
    return bytes;
}

} // namespace

QJsonObject chat_native_error(const QJsonValue& id, const QString& reason)
{
    return {{"id", id}, {"error", QJsonObject{{"code", -32000}, {"message", reason}}}};
}

QString chat_native_id(const QJsonValue& id)
{
    if (!id.isString() && !id.isDouble()) return {};
    return QString::fromUtf8(QJsonDocument(QJsonArray{id}).toJson(QJsonDocument::Compact));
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

qsizetype take_chat_native_media(QJsonObject& item)
{
    if (item.value("type") == "imageGeneration") return item.take("result").toString().size();
    auto result            = item.value("result").toObject();
    const auto from_server = take_media(result, "content");
    if (from_server != 0) item.insert("result", result);
    return from_server + take_media(item, "content") + take_media(item, "contentItems");
}

} // namespace codex
