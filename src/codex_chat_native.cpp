#include "codex_chat_native.h"

#include <QJsonArray>
#include <QJsonDocument>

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

} // namespace codex
