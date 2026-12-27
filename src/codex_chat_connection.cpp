#include "codex_chat_connection.h"

#include "codex_chat_native.h"

#include <logonomic_cli_addon/json_utilities.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat.h>

#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QMetaObject>
#include <QNetworkProxy>
#include <QNetworkRequest>
#include <QThread>
#include <QTimer>
#include <QWebSocket>

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
using Clock = std::chrono::steady_clock;

struct waiting_reply_t
{
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<chat_native_reply_t> result;
};

} // namespace

struct Chat_connection::Impl
{
    QJsonObject binding;
    Event_handler event;
    std::unique_ptr<QThread> thread;
    std::mutex mutex;
    std::condition_variable changed;
    QObject* worker = nullptr;
    QWebSocket* socket = nullptr;
    QEventLoop* loop = nullptr;
    bool connected = false;
    bool stopped = false;
    std::uint64_t next_id = 0;
    std::map<QString, Reply_handler> pending;

    Impl(const addon::Json_value& value, Event_handler handler) : event(std::move(handler))
    {
        binding = QJsonDocument::fromJson(QByteArray::fromStdString(addon::serialize_json(value))).object();
        thread.reset(QThread::create([this] { run(); }));
        thread->start();
    }

    void finish()
    {
        std::map<QString, Reply_handler> callbacks;
        {
            std::lock_guard guard(mutex);
            stopped = true;
            connected = false;
            worker = nullptr;
            socket = nullptr;
            loop = nullptr;
            callbacks.swap(pending);
        }
        changed.notify_all();
        if (event) event({{"method", "unavailable"}, {"params",
            QJsonObject{{"value", QJsonObject{{"reason", "native_transport_closed"}}}}}});
        for (auto& [id, callback] : callbacks) callback({{}, "native_transport_closed", true});
    }

    void run()
    {
        QObject receiver;
        QEventLoop events;
        QWebSocket transport;
        QFileSystemWatcher registration_watch;
        QTimer startup_deadline;
        startup_deadline.setSingleShot(true);
        transport.setProxy(QNetworkProxy::NoProxy);
        transport.setMaxAllowedIncomingFrameSize(k_chat_native_frame_bytes);
        transport.setMaxAllowedIncomingMessageSize(k_chat_native_frame_bytes);
        {
            std::lock_guard guard(mutex);
            if (stopped) return;
            worker = &receiver;
            socket = &transport;
            loop = &events;
        }
        const auto registration = binding.value("registration").toString();
        const auto nonce = binding.value("nonce").toString();
        const auto token = binding.value("token").toString();
        const auto hexadecimal = [](const QString& value, qsizetype size) {
            if (value.size() != size) return false;
            for (const auto character : value) {
                if (!((character >= '0' && character <= '9') || (character >= 'a' && character <= 'f'))) return false;
            }
            return true;
        };
        if (binding.value("schema").toInt() != 2 || !QFileInfo(registration).isAbsolute() ||
            !hexadecimal(nonce, 32) || !hexadecimal(token, 64))
        {
            finish();
            return;
        }
        bool opening = false;
        const auto read_registration = [&] {
            if (opening || !QFileInfo::exists(registration)) return;
            QFile file(registration);
            if (!file.open(QIODevice::ReadOnly) || file.size() > 4096) {
                events.quit();
                return;
            }
            const auto receipt = QJsonDocument::fromJson(file.readAll()).object();
            const QUrl endpoint(receipt.value("endpoint").toString());
            if (receipt.value("version").toInt() != 1 || receipt.value("nonce") != nonce ||
                endpoint.scheme() != "ws" || endpoint.host() != "127.0.0.1" ||
                endpoint.port() <= 0 || endpoint.path() != "/chat" || !endpoint.userInfo().isEmpty() ||
                endpoint.hasQuery() || endpoint.hasFragment())
            {
                events.quit();
                return;
            }
            opening = true;
            registration_watch.removePaths(registration_watch.directories());
            QNetworkRequest request(endpoint);
            request.setRawHeader("Authorization", "Bearer " + token.toUtf8());
            transport.open(request);
        };
        QObject::connect(&registration_watch, &QFileSystemWatcher::directoryChanged, &receiver,
            [&](const QString&) { read_registration(); });
        QObject::connect(&startup_deadline, &QTimer::timeout, &events, &QEventLoop::quit);
        QObject::connect(&transport, &QWebSocket::connected, &receiver, [&] {
            startup_deadline.stop();
            {
                std::lock_guard guard(mutex);
                connected = true;
            }
            changed.notify_all();
        });
        QObject::connect(&transport, &QWebSocket::disconnected, &events, &QEventLoop::quit);
        QObject::connect(&transport, &QWebSocket::errorOccurred, &receiver,
            [&](QAbstractSocket::SocketError) { events.quit(); });
        QObject::connect(&transport, &QWebSocket::binaryMessageReceived, &receiver,
            [&](const QByteArray&) { events.quit(); });
        QObject::connect(&transport, &QWebSocket::textMessageReceived, &receiver, [&](const QString& text) {
            QJsonParseError failure;
            const auto parsed = QJsonDocument::fromJson(text.toUtf8(), &failure);
            if (failure.error != QJsonParseError::NoError || !parsed.isObject()) {
                events.quit();
                return;
            }
            const auto message = parsed.object();
            if (message.contains("method")) {
                if (event) event(message);
                return;
            }
            Reply_handler callback;
            {
                std::lock_guard guard(mutex);
                const auto found = pending.find(message.value("id").toString());
                if (found == pending.end()) return;
                callback = std::move(found->second);
                pending.erase(found);
            }
            if (message.value("result").isObject()) callback({message.value("result").toObject(), {}, true});
            else {
                const auto error = message.value("error").toObject();
                auto reason = error.value("message").toString("native_reply_invalid");
                // A relay reports uncertainty after a response was dispatched
                // without a native acknowledgement. It is not a rejection.
                // A malformed reply likewise cannot prove non-acceptance.
                const bool rejected = error.value("code").isDouble() && error.value("message").isString() &&
                    reason != "native_dispatch_uncertain";
                // Codex takes a message of so many characters, and names a longer one.
                if (error.value("data").toObject().value("input_error_code") == "input_too_large")
                    reason = addon::reason::k_payload_too_large;
                callback({{}, reason.toStdString(), true, rejected});
            }
        });
        if (!registration_watch.addPath(QFileInfo(registration).absolutePath())) {
            finish();
            return;
        }
        startup_deadline.start(15000);
        QTimer::singleShot(0, &receiver, read_registration);
        events.exec();
        transport.abort();
        finish();
    }

    void request(std::string method, QJsonObject parameters, Reply_handler callback)
    {
        std::unique_lock guard(mutex);
        if (stopped || !connected || !worker || pending.size() >= 128) {
            guard.unlock();
            callback({{}, "native_transport_unavailable", false});
            return;
        }
        const auto id = QString::number(++next_id);
        pending.emplace(id, std::move(callback));
        QMetaObject::invokeMethod(worker, [this, id, method = QString::fromStdString(method), parameters = std::move(parameters)] {
            QWebSocket* peer;
            {
                std::lock_guard guard(mutex);
                peer = socket;
            }
            if (!peer || peer->state() != QAbstractSocket::ConnectedState) return;
            const auto frame = QJsonDocument(QJsonObject{
                {"id", id}, {"method", method}, {"params", parameters}}).toJson(QJsonDocument::Compact);
            if (static_cast<std::size_t>(frame.size()) > k_chat_native_frame_bytes) {
                Reply_handler callback;
                {
                    std::lock_guard guard(mutex);
                    callback = std::move(pending.extract(id).mapped());
                }
                callback({{}, addon::reason::k_payload_too_large, false, true});
                return;
            }
            peer->sendTextMessage(QString::fromUtf8(frame));
        }, Qt::QueuedConnection);
    }
};

Chat_connection::Chat_connection(const addon::Json_value& binding, Event_handler event)
    : m_impl(std::make_unique<Impl>(binding, std::move(event)))
{
}

Chat_connection::~Chat_connection()
{
    close();
}

bool Chat_connection::ready(addon::Invocation_context& context)
{
    const auto deadline = Clock::now() + std::chrono::seconds(16);
    std::unique_lock lock(m_impl->mutex);
    while (!m_impl->connected && !m_impl->stopped && !context.cancel_requested() && Clock::now() < deadline) {
        m_impl->changed.wait_for(lock, std::chrono::milliseconds(25));
    }
    return m_impl->connected && !m_impl->stopped && !context.cancel_requested();
}

chat_native_reply_t Chat_connection::call(
    addon::Invocation_context& context, std::string method, QJsonObject parameters)
{
    if (context.cancel_requested()) return {{}, "cancelled", false};
    auto waiting = std::make_shared<waiting_reply_t>();
    m_impl->request(std::move(method), std::move(parameters), [waiting](chat_native_reply_t reply) {
        {
            std::lock_guard guard(waiting->mutex);
            waiting->result = std::move(reply);
        }
        waiting->changed.notify_all();
    });
    const auto deadline = Clock::now() + std::chrono::milliseconds(addon::k_session_chat_window_ms);
    std::unique_lock lock(waiting->mutex);
    while (!waiting->result && !context.cancel_requested() && Clock::now() < deadline) {
        waiting->changed.wait_for(lock, std::chrono::milliseconds(25));
    }
    return waiting->result ? std::move(*waiting->result)
                           : chat_native_reply_t{{}, "native_dispatch_uncertain", true};
}

void Chat_connection::call_async(std::string method, QJsonObject parameters, Reply_handler reply)
{
    m_impl->request(std::move(method), std::move(parameters), std::move(reply));
}

void Chat_connection::close()
{
    {
        std::lock_guard guard(m_impl->mutex);
        if (m_impl->worker) {
            QMetaObject::invokeMethod(m_impl->worker, [impl = m_impl.get()] {
                if (impl->socket) impl->socket->close();
                if (impl->loop) impl->loop->quit();
            }, Qt::QueuedConnection);
        }
        else m_impl->stopped = true;
    }
    if (m_impl->thread && QThread::currentThread() != m_impl->thread.get()) m_impl->thread->wait();
}

} // namespace codex
