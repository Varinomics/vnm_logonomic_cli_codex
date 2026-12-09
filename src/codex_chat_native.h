#pragma once

#include <QJsonObject>
#include <QString>

#include <cstddef>

namespace codex {

inline constexpr const char* k_chat_launch_environment = "VNM_CODEX_CHAT_LAUNCH";
inline constexpr const char* k_chat_token_environment = "VNM_CODEX_CHAT_TOKEN";
inline constexpr std::size_t k_chat_native_frame_bytes = 64 * 1024 * 1024;
inline constexpr std::size_t k_chat_native_state_bytes = 8 * 1024 * 1024;
inline constexpr std::size_t k_chat_native_item_limit = 16384;

/// Private provider protocol. The launch binding never leaves the authenticated
/// adapter route. A native thread's holders are independent of terminal focus.
QJsonObject chat_native_error(const QJsonValue& id, const QString& reason);
QString chat_native_id(const QJsonValue& id);

} // namespace codex
