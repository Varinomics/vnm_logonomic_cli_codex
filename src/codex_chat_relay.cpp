#include "codex_chat_native.h"
#include "codex_host_tools.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/session_contracts.h>

#include <QByteArrayView>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QNetworkProxy>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QSet>
#include <QStringDecoder>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketServer>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

namespace addon = logonomic::cli_addon;

// What a peer or a program may still need for what it has at the end.
constexpr int k_exit_grace_ms = 2000;

QByteArray encoded(const QJsonObject& value)
{
    return QJsonDocument(value).toJson(QJsonDocument::Compact);
}

struct Native_item
{
    QString     turn_id;
    QJsonObject item;
    QString     state;
};

QJsonObject envelope(const Native_item& entry)
{
    return {{"turnId", entry.turn_id}, {"item", entry.item}, {"state", entry.state}};
}

struct Given_input
{
    QJsonObject   parameters;
    QString       turn;
    // A turn can end while Codex is still telling us which one took the input.
    QSet<QString> interrupted_before_receipt;
    bool          shown = false;
};

struct thread_entry_t
{
    QJsonObject metadata;
    QList<QString> order;
    QHash<QString, Native_item> items;
    QSet<QString> streams;
    bool terminal = false;
    bool releasing = false;
    bool available = true;
    bool whole_history = true;
    bool seeding = false;
    QString turn;               // the one that is running
    bool interrupting = false;  // it is to end before its answer is complete
    QSet<QString> calls;        // of the host's tools: begun in this turn, and their result is not yet with Codex
};

struct stream_owner_t
{
    QString thread_id;
    QPointer<QWebSocket> peer;
};

struct native_call_t
{
    QPointer<QWebSocket> peer;
    QJsonValue id;
    QString method;
    QJsonObject parameters;
    QString stream_id;
    bool terminal = false;
    // The relay itself has asked.
    std::function<void(const QJsonObject& result)> answered = {};
};

struct pending_request_t
{
    QJsonObject request;
    QString thread_id;
    bool claimed = false;
    QPointer<QWebSocket> responder;
    QJsonValue response_id;
};

/// The tools of a conversation that may use those of the host alone. Codex
/// offered the model no other before it was started. What it reports of its
/// tools shows whether it keeps to that.
class Tool_guard
{
public:
    explicit Tool_guard(const QStringList& tools) : m_tools(tools.begin(), tools.end()) {}

    // The name of a tool in this message that the conversation may not use.
    std::optional<QString> violation(const QJsonObject& message) const
    {
        const auto method     = message.value("method").toString();
        const auto parameters = message.value("params").toObject();
        if (method == "item/started" || method == "item/completed") {
            return foreign_item(parameters.value("item").toObject());
        }
        if (method == "item/tool/call") {
            const auto tool = parameters.value("tool").toString();
            return m_tools.contains(tool) ? std::nullopt : std::optional(tool);
        }
        // A tool asks whether it may run or asks the person. The tools of the
        // host do nothing of this.
        if (message.contains("id") && method.startsWith("item/")) {
            return method;
        }
        return std::nullopt;
    }

private:
    // Codex has started this tool.
    std::optional<QString> foreign_item(const QJsonObject& item) const
    {
        static const QSet<QString> without_tool{
            "userMessage", "hookPrompt", "agentMessage", "reasoning", "plan", "contextCompaction"};
        const auto type = item.value("type").toString();
        const auto tool = item.value("tool").toString();
        if (without_tool.contains(type) || (type == "dynamicToolCall" && m_tools.contains(tool))) {
            return std::nullopt;
        }
        return tool.isEmpty() ? type : tool;
    }

    QSet<QString> m_tools;
};

/// What the person, the model and the tools have said, in the form in which a
/// model reads it. Codex stores nothing of a confined conversation, so a later
/// launch gives it this back.
class Conversation_record
{
public:
    bool open(const QString& path, bool continues)
    {
        m_file.setFileName(path);
        if (!continues) {
            return m_file.open(QIODevice::Append);
        }
        if (!m_file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
            return false;
        }
        QJsonArray    earlier;
        QSet<QString> calls;
        bool has_message  = false;
        bool pending_note = false;
        while (!m_file.atEnd()) {
            const auto start = m_file.pos();
            const auto line  = m_file.readLine();
            if (line.isEmpty() || m_file.error() != QFileDevice::NoError) {
                return false;
            }
            if (QByteArrayView(line).trimmed().isEmpty()) {
                continue;
            }
            QJsonParseError error;
            const auto item = QJsonDocument::fromJson(line, &error).object();
            if (error.error != QJsonParseError::NoError) {
                // Only an unfinished write at EOF can follow a usable history.
                // Skipping a complete bad line would change what the model knows.
                if (!m_file.atEnd() || !unfinished(line, error)) {
                    return false;
                }
                m_torn_at = start;
                break;
            }
            if (!valid_item(item, calls)) {
                return false;
            }
            // add_message writes the host's context immediately before its
            // input. A complete note cannot be passed to a different turn.
            const auto role = item.value("type") == "message" ? item.value("role").toString() : QString{};
            if (pending_note && role != "user") {
                return false;
            }
            pending_note = role == "developer";
            has_message |= role == "user";
            earlier.push_back(item);
            m_needs_separator = !line.endsWith('\n');
        }
        if (!has_message || pending_note || m_file.error() != QFileDevice::NoError) {
            return false;
        }
        m_earlier = std::move(earlier);
        return true;
    }

    QJsonArray take_earlier() { return std::exchange(m_earlier, {}); }

    // Keep the source untouched until Codex has accepted its contents.
    bool resume_writing()
    {
        if (m_torn_at && (!m_file.resize(*m_torn_at) || !m_file.seek(*m_torn_at))) {
            return false;
        }
        return !m_needs_separator || write("\n");
    }

    bool add_message(const QJsonObject& turn)
    {
        for (const auto& context : turn.value("additionalContext").toObject()) {
            if (!add({{"type", "message"}, {"role", "developer"},
                {"content", QJsonArray{part("input_text", context.toObject().value("value").toString())}}}))
            {
                return false;
            }
        }
        QJsonArray content;
        for (const auto& value : turn.value("input").toArray()) {
            const auto input = value.toObject();
            content.push_back(input.value("type") == "text"
                ? part("input_text", input.value("text").toString()) : attached(input));
        }
        return add({{"type", "message"}, {"role", "user"}, {"content", content}});
    }

    bool add_answer(const QJsonObject& item)
    {
        QJsonObject message{{"type", "message"}, {"role", "assistant"},
            {"content", QJsonArray{part("output_text", item.value("text").toString())}}};
        if (item.value("phase").isString()) message.insert("phase", item.value("phase"));
        return add(message);
    }

    bool add_call(const QJsonObject& call)
    {
        return add({{"type", "function_call"}, {"call_id", call.value("callId")}, {"name", call.value("tool")},
            {"arguments", QString::fromUtf8(encoded(call.value("arguments").toObject()))}});
    }

    bool add_result(const QJsonObject& call, const QJsonObject& result)
    {
        QJsonArray output;
        for (const auto& value : result.value("contentItems").toArray()) {
            const auto item = value.toObject();
            output.push_back(item.value("type") == "inputText"
                ? part("input_text", item.value("text").toString())
                : QJsonObject{{"type", "input_image"}, {"image_url", item.value("imageUrl")}});
        }
        return add({{"type", "function_call_output"}, {"call_id", call.value("callId")}, {"output", output}});
    }

private:
    static bool unfinished(const QByteArray& line, const QJsonParseError& error)
    {
        if (!line.startsWith('{') || line.endsWith('\n') || error.offset < 0) {
            return false;
        }
        // Qt points to the start of the character. A streaming decoder
        // recognizes a lone lead byte but can defer a bad second byte.
        if (error.error == QJsonParseError::IllegalUTF8String && error.offset < line.size()) {
            const auto tail = QByteArrayView(line).sliced(error.offset);
            if (tail.size() == 1) {
                QStringDecoder decoder(QStringDecoder::Utf8);
                const QString text = decoder.decode(tail);
                return text.isEmpty() && !decoder.hasError();
            }
            // After the second byte any remaining continuation bytes can
            // be 0x80. Check that the character can actually be completed.
            if (tail.size() > 3) return false;
            const auto prefix = tail.toByteArray();
            return (prefix + '\x80').isValidUtf8() || (prefix + "\x80\x80").isValidUtf8();
        }
        // For an escape Qt points just past the backslash or the 'u'.
        if (error.error == QJsonParseError::IllegalEscapeSequence && error.offset <= line.size()) {
            const auto tail = QByteArrayView(line).sliced(error.offset);
            if (tail.isEmpty() && line.endsWith('\\')) return true;
            return QByteArrayView(line).first(error.offset).endsWith("\\u") && tail.size() < 4 &&
                std::ranges::all_of(tail, [](unsigned char digit) { return std::isxdigit(digit); });
        }
        if (error.offset < line.size()) {
            return false;
        }
        return error.error == QJsonParseError::UnterminatedString ||
            error.error == QJsonParseError::UnterminatedObject ||
            error.error == QJsonParseError::UnterminatedArray ||
            (error.error == QJsonParseError::MissingNameSeparator && line.endsWith('"'));
    }

    static bool valid_media(const QJsonValue& url)
    {
        const auto media = codex::chat_native_media(url.toString());
        return media && addon::decode_base64(media->base64.toLatin1());
    }

    static bool valid_parts(const QJsonArray& parts, const QString& role)
    {
        for (const auto& value : parts) {
            const auto part = value.toObject();
            const auto type = part.value("type");
            if (type == (role == "assistant" ? "output_text" : "input_text") && part.value("text").isString()) {
                if ((role == "developer" || role == "user") && part.value("text").toString().isEmpty()) {
                    return false;
                }
                continue;
            }
            if ((role == "user" || role == "tool") && type == "input_image" && valid_media(part.value("image_url"))) {
                continue;
            }
            if (role == "user" && type == "input_audio" && valid_media(part.value("audio_url"))) {
                continue;
            }
            return false;
        }
        return true;
    }

    // A previous launch may have offered different tools. A missing result
    // means the program ended during a call, which must stay unanswered.
    static bool valid_item(const QJsonObject& item, QSet<QString>& calls)
    {
        const auto type = item.value("type");
        if (type == "message") {
            const auto role    = item.value("role").toString();
            const auto content = item.value("content").toArray();
            return (role == "user" || role == "developer" || role == "assistant") &&
                !content.isEmpty() && valid_parts(content, role);
        }
        const auto id = item.value("call_id").toString();
        if (id.isEmpty()) {
            return false;
        }
        if (type == "function_call") {
            calls.insert(id);
            return !item.value("name").toString().isEmpty() &&
                QJsonDocument::fromJson(item.value("arguments").toString().toUtf8()).isObject();
        }
        const auto output = item.value("output");
        return type == "function_call_output" && calls.remove(id) && output.isArray() &&
            valid_parts(output.toArray(), "tool");
    }

    static QJsonObject part(const char* type, const QString& text) { return {{"type", type}, {"text", text}}; }

    // The items of the Responses API have no place for the name of a file.
    static QJsonObject attached(const QJsonObject& input)
    {
        auto media = codex::chat_native_media(input.value("url").toString()).value();
        media.name.clear();
        const bool is_image = input.value("type") == "image";
        return {{"type", is_image ? "input_image" : "input_audio"},
            {is_image ? "image_url" : "audio_url", codex::chat_native_media_url(media)}};
    }

    bool add(const QJsonObject& item)         { return write(encoded(item) + '\n');                         }
    bool write(const QByteArray& line)        { return m_file.write(line) == line.size() && m_file.flush(); }

    QFile                 m_file;
    QJsonArray            m_earlier;
    std::optional<qint64> m_torn_at;
    bool                  m_needs_separator = false;
};

/// One stock app-server connection, shared by its stock terminal and rich view.
/// A terminal unsubscribe releases only its own holder when rich still owns one.
/// A confined conversation has no terminal; the relay itself begins it.
class Chat_relay : public QObject
{
public:
    explicit Chat_relay(QJsonObject launch)
        : m_server(QStringLiteral("Logonomic Codex"), QWebSocketServer::NonSecureMode),
          m_launch(std::move(launch))
    {
        m_token = m_launch.value("token").toString().toUtf8();
        m_registration = m_launch.value("registration").toString();
        m_server.setProxy(QNetworkProxy::NoProxy);
        m_server.setMaxPendingConnections(8);
        connect(&m_server, &QWebSocketServer::newConnection, this, [this] { accept(); });
        connect(&m_backend, &QProcess::readyReadStandardOutput, this, [this] { read_backend(); });
        connect(&m_backend, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) stop(3);
        });
        connect(&m_backend, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
            if (!m_stopping && !m_violated) stop(3);
            if (m_stopping && m_terminal.state() == QProcess::NotRunning) QCoreApplication::exit(m_exit_code);
        });
        connect(&m_terminal, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            stop(status == QProcess::NormalExit ? code : 3);
        });
        connect(&m_terminal, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) stop(3);
        });
    }

    ~Chat_relay() override
    {
        QFile::remove(m_registration);
        if (m_terminal.state() != QProcess::NotRunning) m_terminal.kill();
        if (m_backend.state() != QProcess::NotRunning) m_backend.kill();
    }

    bool start()
    {
        const auto arguments = QCoreApplication::arguments().mid(1);
        const auto prefix = m_launch.value("prefix_size").toInt();
        const auto backend = m_launch.value("backend").toArray();
        if (m_token.size() != 64 || m_registration.isEmpty() || !QFileInfo(m_registration).isAbsolute() ||
            prefix < 1 || prefix > arguments.size() || backend.isEmpty() ||
            !m_server.listen(QHostAddress::LocalHost, 0))
        {
            return false;
        }
        QStringList backend_arguments;
        for (const auto& value : backend) {
            if (!value.isString() || value.toString().isEmpty()) return false;
            backend_arguments.push_back(value.toString());
        }
        m_backend.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        auto backend_environment = QProcessEnvironment::systemEnvironment();
        backend_environment.remove(codex::k_chat_launch_environment);
        backend_environment.remove(codex::k_chat_token_environment);
        m_backend.setProcessEnvironment(backend_environment);
        if (m_launch.contains("confined") && !read_confinement(backend_environment)) return false;
        auto terminal_arguments = arguments;
        const auto address = QStringLiteral("ws://127.0.0.1:%1").arg(m_server.serverPort());
        terminal_arguments.insert(prefix, "--remote");
        terminal_arguments.insert(prefix + 1, address);
        terminal_arguments.insert(prefix + 2, "--remote-auth-token-env");
        terminal_arguments.insert(prefix + 3, codex::k_chat_token_environment);
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.remove(codex::k_chat_launch_environment);
        environment.insert(codex::k_chat_token_environment, QString::fromUtf8(m_token));
        m_terminal.setProcessEnvironment(environment);
        m_terminal.setProcessChannelMode(QProcess::ForwardedChannels);
        m_terminal.setInputChannelMode(QProcess::ForwardedInputChannel);
#ifdef _WIN32
        m_terminal.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
            if (GetConsoleCP() != 0) args->flags &= ~CREATE_NO_WINDOW;
        });
#endif
        QSaveFile registration(m_registration);
        if (!registration.open(QIODevice::WriteOnly)) return false;
        registration.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
        const auto receipt = encoded({{"version", 1}, {"endpoint", address + "/chat"},
            {"nonce", m_launch.value("nonce")}});
        if (registration.write(receipt) != receipt.size() || !registration.commit()) return false;
        if (!m_refusal.isEmpty()) {
            // The host gets the refusal from list. There is no thread to start.
            m_initialized = true;
            return true;
        }
        connect(&m_backend, &QProcess::started, this, [this, terminal_arguments] {
            if (m_guard) begin_confined();
            else m_terminal.start(terminal_arguments.front(), terminal_arguments.mid(1));
        });
        m_backend.start(backend_arguments.front(), backend_arguments.mid(1));
        QTimer::singleShot(15000, this, [this] {
            if (!m_initialized && !m_stopping) stop(3);
        });
        return true;
    }

private:
    // What the preparation has written down for a confined conversation. It
    // holds the host's instructions, which can be too long for a variable.
    bool read_confinement(const QProcessEnvironment& environment)
    {
        QFile file(m_launch.value("conversation").toString());
        if (!file.open(QIODevice::ReadOnly)) return false;
        const auto conversation = QJsonDocument::fromJson(file.readAll()).object();
        const auto command      = conversation.value("command").toVariant().toStringList();
        const auto tools        = conversation.value("tools").toVariant().toStringList();
        m_thread = conversation.value("thread").toObject();
        if (command.isEmpty() || tools.isEmpty() || m_thread.isEmpty()) {
            return false;
        }
        const auto continues = conversation.value("continues").toBool();
        if (!m_record.open(conversation.value("record").toString(), continues)) {
            if (!continues) {
                return false;
            }
            m_refusal = addon::reason::k_conversation_unavailable;
            return true;
        }
        m_guard.emplace(tools);
        m_tools = std::make_unique<codex::Host_tools>(command, tools, environment,
            [this](const QString& reason) { give_up(reason); });
        return true;
    }

    // Nobody sits at a terminal of Codex, so the relay is its only client.
    void begin_confined()
    {
        ask("initialize",
            {
                {"clientInfo",   QJsonObject{{"name", "logonomic"}, {"version", "0"}}},
                {"capabilities", QJsonObject{{"experimentalApi", true}}},
            },
            [this](const QJsonObject&) {
                m_initialized = true;
                upstream({{"method", "initialized"}});
                ask("account/read", {{"refreshToken", false}}, [this](const QJsonObject& answer) {
                    if (answer.value("requiresOpenaiAuth").toBool() && !answer.value("account").isObject()) {
                        m_refusal = addon::reason::k_sign_in_required;
                        return;
                    }
                    m_tools->start([this](const QJsonArray& tools) { begin_thread(tools); });
                });
            });
    }

    void begin_thread(const QJsonArray& tools)
    {
        m_thread.insert("dynamicTools", tools);
        ask("thread/start", m_thread, [this](const QJsonObject& result) {
            if (!result.value("isolatedDynamicTools").toBool()) {
                m_refusal = addon::reason::k_tool_confinement_unavailable;
                return;
            }
            const auto begin = [this, result] { seed(result, {{}, {}, "thread/start", m_thread, {}, true}); };
            const auto earlier = m_record.take_earlier();
            if (earlier.isEmpty()) {
                begin();
                return;
            }
            ask("thread/inject_items",
                {{"threadId", result.value("thread").toObject().value("id")}, {"items", earlier}},
                [this, begin](const QJsonObject&) {
                    if (!m_record.resume_writing()) {
                        m_refusal = addon::reason::k_conversation_unavailable;
                        return;
                    }
                    begin();
                });
        });
    }

    // Whether the conversation goes on. What a later launch cannot tell the
    // model would show in nothing but its answers.
    bool require_recorded(bool recorded)
    {
        if (!recorded) give_up("The conversation could not be recorded.");
        return recorded;
    }

    // Without the answer there is no conversation.
    void ask(const QString& method, const QJsonObject& parameters,
        std::function<void(const QJsonObject& result)> answered)
    {
        upstream({{"id", method}, {"method", method}, {"params", parameters}},
            {{}, {}, method, parameters, {}, false, std::move(answered)});
    }

    // Codex wants something of its only client.
    void answer(const QJsonObject& request)
    {
        const auto id = request.value("id");
        if (request.value("method") != "item/tool/call") {
            upstream({{"id", id}, {"error", QJsonObject{{"code", -32601}, {"message", "Not offered."}}}});
            return;
        }
        // With a call but no result the model learns later that it was cut off.
        const auto call = request.value("params").toObject();
        if (!require_recorded(m_record.add_call(call))) return;
        const auto answered = [this, id, call](const QJsonObject& result) {
            if (require_recorded(m_record.add_result(call, result))) {
                upstream({{"id", id}, {"result", result}});
            }
        };
        auto& thread = m_threads[call.value("threadId").toString()];
        if (thread.interrupting) {
            const QJsonObject text{{"type", "inputText"}, {"text", "The answer was ended before this call. Nothing was done."}};
            answered({{"contentItems", QJsonArray{text}}, {"success", false}});
            return;
        }
        thread.calls.insert(call.value("callId").toString());
        m_tools->call(call.value("tool").toString(), call.value("arguments"), answered);
    }

    void give_up(const QString& reason)
    {
        std::fprintf(stderr, "%s\n", qUtf8Printable(reason));
        stop(3);
    }

    bool send(QWebSocket* peer, const QJsonObject& value)
    {
        if (!peer || peer->state() != QAbstractSocket::ConnectedState) {
            return false;
        }
        const auto bytes = encoded(value);
        if (!codex::chat_native_message_fits(bytes)) {
            peer->close(QWebSocketProtocol::CloseCodeTooMuchData);
            return false;
        }
        if (peer->sendTextMessage(QString::fromUtf8(bytes)) != bytes.size()) {
            peer->abort();
            return false;
        }
        return true;
    }

    void result(QWebSocket* peer, const QJsonValue& id, const QJsonObject& value)
    {
        send(peer, {{"id", id}, {"result", value}});
    }

    void error(QWebSocket* peer, const QJsonValue& id, const QString& reason)
    {
        send(peer, codex::chat_native_error(id, reason));
    }

    void upstream(QJsonObject message, native_call_t call = {})
    {
        if (m_violated) {
            if (call.peer) error(call.peer, call.id, addon::reason::k_tool_confinement_violated);
            return;
        }
        if (m_stopping || m_backend.state() != QProcess::Running) {
            if (call.peer) error(call.peer, call.id, "native_transport_unavailable");
            stop(3);
            return;
        }
        if (message.contains("method") && message.contains("id")) {
            if (m_calls.size() >= 1024 || m_next_id == std::numeric_limits<std::uint64_t>::max()) {
                if (call.peer) error(call.peer, call.id, "native_request_capacity");
                return;
            }
            const auto id = QStringLiteral("logonomic:%1").arg(++m_next_id);
            if (m_guard && call.method == "turn/start") {
                const auto client = call.parameters.value("clientUserMessageId").toString();
                m_given.insert(client, Given_input{std::move(call.parameters), {}, {}});
                call.parameters = {{"clientUserMessageId", client}};
            }
            message.insert("id", id);
            m_calls.insert(id, std::move(call));
        }
        const auto bytes = encoded(message) + '\n';
        if (m_backend.write(bytes) != bytes.size()) stop(3);
    }

    void accept()
    {
        while (m_server.hasPendingConnections()) {
            auto* peer = m_server.nextPendingConnection();
            if (!peer) continue;
            peer->setParent(this);
            const auto request = peer->request();
            const auto path = request.url().path();
            if (m_stopping || request.rawHeader("Authorization") != "Bearer " + m_token ||
                !request.rawHeader("Origin").isEmpty() ||
                (path != "/" && path != "/chat") ||
                (path == "/" && m_terminal_peer) || m_peers.size() >= 16)
            {
                peer->close(QWebSocketProtocol::CloseCodePolicyViolated);
                peer->deleteLater();
                continue;
            }
            const bool terminal = path == "/";
            if (terminal) m_terminal_peer = peer;
            m_peers.insert(peer);
            connect(peer, &QWebSocket::textMessageReceived, this,
                [this, peer, terminal](const QString& text) {
                    QJsonParseError failure;
                    const auto document = QJsonDocument::fromJson(text.toUtf8(), &failure);
                    if (failure.error != QJsonParseError::NoError || !document.isObject()) {
                        peer->close(QWebSocketProtocol::CloseCodeWrongDatatype);
                        return;
                    }
                    if (terminal) terminal_message(peer, document.object());
                    else control_message(peer, document.object());
                });
            connect(peer, &QWebSocket::binaryMessageReceived, this, [peer](const QByteArray&) {
                peer->close(QWebSocketProtocol::CloseCodeWrongDatatype);
            });
            connect(peer, &QWebSocket::disconnected, this, [this, peer, terminal] {
                m_peers.remove(peer);
                const auto streams = m_streams.keys();
                for (const auto& id : streams) {
                    if (m_streams.value(id).peer == peer) release_stream(id);
                }
                if (terminal && !m_stopping) stop(3);
                peer->deleteLater();
            });
        }
    }

    void terminal_message(QWebSocket* peer, QJsonObject message)
    {
        const auto method = message.value("method").toString();
        const auto id = message.value("id");
        auto parameters = message.value("params").toObject();
        if (method.isEmpty()) {
            const auto key = codex::chat_native_id(id);
            auto pending = m_requests.find(key);
            if (pending == m_requests.end() || pending->claimed) return;
            pending->claimed = true;
            if (pending->thread_id.isEmpty()) m_requests.erase(pending);
            upstream(std::move(message));
            return;
        }
        if (method == "thread/unsubscribe") {
            auto thread = m_threads.find(parameters.value("threadId").toString());
            if (thread != m_threads.end() && !thread->streams.isEmpty()) {
                thread->terminal = false;
                result(peer, id, {{"status", "unsubscribed"}});
                return;
            }
            if (thread != m_threads.end()) thread->releasing = true;
        }
        if (!m_initial_applied && (method == "thread/start" || method == "thread/resume")) {
            const auto overrides = m_launch.value("initial_overrides").toObject();
            for (auto it = overrides.begin(); it != overrides.end(); ++it) parameters.insert(it.key(), it.value());
            if (overrides.contains("sandbox")) parameters.remove("permissions");
            message.insert("params", parameters);
        }
        // The native listener serializes this bootstrap with its event stream.
        // Capture a bounded native page even when the TUI elects lazy history.
        if (method == "thread/resume" && parameters.value("excludeTurns").toBool())
        {
            auto page = parameters.value("initialTurnsPage").toObject();
            if (page.isEmpty()) page = {{"limit", 20}, {"sortDirection", "desc"}};
            page.insert("itemsView", "full");
            parameters.insert("initialTurnsPage", page);
            message.insert("params", parameters);
        }
        if (method == "thread/revert") {
            m_reverts[parameters.value("threadId").toString()].push_back(
                parameters.value("beforeTurnId").toString());
        }
        native_call_t call{peer, id, method, parameters, {}, true};
        upstream(std::move(message), std::move(call));
    }

    void control_message(QWebSocket* peer, const QJsonObject& message)
    {
        const auto id = message.value("id");
        const auto method = message.value("method").toString();
        const auto parameters = message.value("params").toObject();
        if (codex::chat_native_id(id).isEmpty()) {
            peer->close(QWebSocketProtocol::CloseCodeWrongDatatype);
            return;
        }
        if (!m_initialized || m_stopping) {
            error(peer, id, "native_runtime_unavailable");
            return;
        }
        if (method == "list") {
            if (!m_refusal.isEmpty()) {
                error(peer, id, m_refusal);
                return;
            }
            QJsonArray candidates;
            for (auto it = m_threads.cbegin(); it != m_threads.cend(); ++it) {
                if (!it->available || it->releasing || (!it->terminal && it->streams.isEmpty())) continue;
                if (!it->metadata.value("canAcceptDirectInput").toBool()) continue;
                const auto label = it->metadata.value("name").toString(
                    it->metadata.value("preview").toString(it.key()));
                candidates.push_back(QJsonObject{{"id", it.key()}, {"label", label}});
            }
            result(peer, id, {{"conversations", candidates}});
            return;
        }
        const auto stream_id = parameters.value("streamId").toString();
        if (stream_id.isEmpty() || stream_id.size() > 256) {
            error(peer, id, "native_stream_invalid");
            return;
        }
        if (method == "open") {
            const auto thread_id = parameters.value("threadId").toString();
            auto thread = m_threads.find(thread_id);
            if (m_streams.contains(stream_id) || m_streams.size() >= 128 ||
                thread == m_threads.end() || !thread->available || thread->releasing ||
                (!thread->terminal && thread->streams.isEmpty()) ||
                !thread->metadata.value("canAcceptDirectInput").toBool())
            {
                error(peer, id, "native_conversation_unavailable");
                return;
            }
            thread->streams.insert(stream_id);
            m_streams.insert(stream_id, {thread_id, peer});
            if (snapshot(stream_id)) {
                result(peer, id, {});
            }
            return;
        }
        const auto owner = m_streams.constFind(stream_id);
        if (owner == m_streams.cend() || owner->peer != peer) {
            error(peer, id, "native_stream_unavailable");
            return;
        }
        const auto thread_id = owner->thread_id;
        if (method == "close") {
            release_stream(stream_id);
            result(peer, id, {});
            return;
        }
        if (method == "respond") {
            const auto key = codex::chat_native_id(parameters.value("requestId"));
            auto pending = m_requests.find(key);
            if (pending == m_requests.end() || pending->thread_id != thread_id || pending->claimed ||
                !parameters.value("result").isObject())
            {
                error(peer, id, "native_request_resolved");
                return;
            }
            pending->claimed = true;
            pending->responder = peer;
            pending->response_id = id;
            upstream({{"id", pending->request.value("id")}, {"result", parameters.value("result")}});
            return;
        }
        if (method == "interrupt") {
            auto& thread = m_threads[thread_id];
            if (thread.turn.isEmpty()) {
                error(peer, id, codex::k_chat_native_idle);
                return;
            }
            // Codex answers when the turn is over, which every view sees anyway.
            result(peer, id, {});
            if (!std::exchange(thread.interrupting, true)) interrupt_when_possible(thread_id);
            return;
        }
        static const QSet<QString> methods{
            "turn/start", "mcpServer/resource/read", "mcpServer/tool/call", "mcpServerStatus/list",
            "thread/items/list", "thread/items/read", "thread/turns/list"
        };
        const auto native_method = parameters.value("method").toString();
        auto native_parameters = parameters.value("params").toObject();
        // Codex would ask the person's servers.
        const bool beyond_host = m_guard && native_method.startsWith("mcpServer");
        if (method != "rpc" || !methods.contains(native_method) || beyond_host ||
            (native_parameters.contains("threadId") && native_parameters.value("threadId") != thread_id))
        {
            error(peer, id, "native_operation_unsupported");
            return;
        }
        const auto thread = m_threads.constFind(thread_id);
        if (thread == m_threads.cend() || !thread->available || thread->releasing) {
            error(peer, id, "native_conversation_unavailable");
            return;
        }
        native_parameters.insert("threadId", thread_id);
        native_call_t call{peer, id, native_method, native_parameters, stream_id, false};
        upstream({{"id", id}, {"method", native_method}, {"params", native_parameters}}, std::move(call));
    }

    bool update(const QString& stream_id, const QString& method, const QJsonObject& value)
    {
        const auto owner = m_streams.value(stream_id);
        return send(owner.peer, {{"method", method}, {"params", QJsonObject{
            {"streamId", stream_id}, {"value", value}}}});
    }

    // Keep each item in its own message, as for live changes. The view
    // replaces the previous history only when it receives the final reset.
    bool snapshot(const QString& stream_id)
    {
        const auto thread_id = m_streams.value(stream_id).thread_id;
        const auto thread    = m_threads.constFind(thread_id);
        if (thread == m_threads.cend()) {
            return false;
        }
        for (const auto& id : thread->order) {
            if (!update(stream_id, "historyItem", envelope(thread->items.value(id)))) {
                return false;
            }
        }
        for (const auto& request : m_requests) {
            if (request.thread_id == thread_id && !request.claimed &&
                !update(stream_id, "historyRequest", request.request))
            {
                return false;
            }
        }
        return update(stream_id, "reset", {{"thread", thread->metadata}, {"wholeHistory", thread->whole_history},
            {"working", !thread->turn.isEmpty()}});
    }

    void reset_views(const QString& thread_id)
    {
        const auto streams = m_threads[thread_id].streams;
        for (const auto& id : streams) {
            snapshot(id);
        }
    }

    static void turn_over(thread_entry_t& thread)
    {
        thread.turn.clear();
        thread.interrupting = false;
        thread.calls.clear();
    }

    void input_receipt(const QString& client, const QJsonObject& reply)
    {
        auto given = m_given.find(client);
        // A message put into the conversation before its receipt is already recorded.
        if (given == m_given.end()) {
            return;
        }
        const auto turn = reply.value("result").toObject().value("turn").toObject().value("id").toString();
        if (reply.contains("error") || (!given->shown && given->interrupted_before_receipt.contains(turn))) {
            m_given.erase(given);
            return;
        }
        given->turn = turn;
        given->interrupted_before_receipt.clear();
    }

    void discard_unshown(const QString& turn)
    {
        for (auto it = m_given.begin(); it != m_given.end();) {
            if (!it->shown && it->turn == turn) {
                it = m_given.erase(it);
                continue;
            }
            if (!it->shown && it->turn.isEmpty()) {
                it->interrupted_before_receipt.insert(turn);
            }
            ++it;
        }
    }

    // What a tool of the host does cannot be taken back. Codex, and with it the
    // model, has to know of it before the turn ends.
    void interrupt_when_possible(const QString& thread_id)
    {
        const auto& thread = m_threads[thread_id];
        if (!thread.interrupting || !thread.calls.isEmpty()) return;
        const QJsonObject parameters{{"threadId", thread_id}, {"turnId", thread.turn}};
        upstream({{"id", "interrupt"}, {"method", "turn/interrupt"}, {"params", parameters}},
            {{}, {}, "turn/interrupt", parameters, {}, false});
    }

    void publish(const QString& thread_id, const QString& method, const QJsonObject& value)
    {
        const auto thread = m_threads.constFind(thread_id);
        if (thread == m_threads.cend()) {
            return;
        }
        const auto streams = thread->streams;
        for (const auto& id : streams) {
            update(id, method, value);
        }
    }

    void item(const QString& thread_id, const QString& turn_id, const QJsonObject& value, const QString& state)
    {
        auto thread = m_threads.find(thread_id);
        const auto id = value.value("id").toString();
        if (thread == m_threads.end() || !thread->available || id.isEmpty()) {
            return;
        }
        const Native_item entry{turn_id, value, state};
        if (!thread->items.contains(id)) {
            thread->order.push_back(id);
        }
        thread->items.insert(id, entry);
        if (!thread->seeding) {
            publish(thread_id, "item", envelope(entry));
        }
    }

    void seed(const QJsonObject& response, const native_call_t& call)
    {
        const auto metadata = response.value("thread").toObject();
        const auto id = metadata.value("id").toString();
        if (id.isEmpty() || (!m_threads.contains(id) && m_threads.size() >= 128)) return;
        auto& thread = m_threads[id];
        thread.metadata = metadata;
        thread.metadata.remove("turns");
        thread.terminal = true;
        thread.releasing = false;
        thread.available = true;
        thread.seeding = true;
        thread.items.clear();
        thread.order.clear();
        turn_over(thread);
        const auto turns = metadata.value("turns").toArray();
        const auto page = response.value("initialTurnsPage").toObject();
        const auto history = page.isEmpty() ? turns : page.value("data").toArray();
        // Codex leaves the turns out of a stored thread that has pages. One
        // that begins here has none, whatever the way it will be stored.
        thread.whole_history = call.method == "thread/start" ||
            (page.isEmpty() ? metadata.value("historyMode").toString() != "paginated" : page.value("nextCursor").isNull());
        QList<QJsonObject> ordered;
        for (const auto& turn : history) ordered.push_back(turn.toObject());
        if (!page.isEmpty() && call.parameters.value("initialTurnsPage").toObject().value("sortDirection") != "asc")
            std::reverse(ordered.begin(), ordered.end());
        for (const auto& turn : ordered) {
            const auto turn_id = turn.value("id").toString();
            const auto status = turn.value("status").toString();
            thread.turn = status == "inProgress" ? turn_id : QString{};
            for (const auto& value : turn.value("items").toArray()) {
                const auto entry = value.toObject();
                const bool completed = (entry.contains("completedAtMs") && !entry.value("completedAtMs").isNull()) ||
                    entry.value("status") == "completed" || entry.value("status") == "failed";
                item(id, turn_id, entry, status == "inProgress" && !completed ? "streaming" : "complete");
            }
        }
        thread.seeding = false;
        reset_views(id);
    }

    void native_event(const QJsonObject& message)
    {
        const auto method = message.value("method").toString();
        const auto parameters = message.value("params").toObject();
        const auto thread_id = parameters.value("threadId").toString();
        if (method == "thread/closed" || method == "thread/archived" || method == "thread/deleted") {
            retire_requests(thread_id);
            invalidate(thread_id, "native_conversation_closed");
            m_threads.remove(thread_id);
            return;
        }
        if (method == "account/updated" && parameters.value("reason").toString() != "workspaceRoutingReady") {
            const auto threads = m_threads.keys();
            for (const auto& id : threads) invalidate(id, "native_account_changed");
        }
        if (method == "mcpServer/startupStatus/updated") {
            if (thread_id.isEmpty()) {
                const auto threads = m_threads.keys();
                for (const auto& id : threads) publish(id, "catalogChanged", parameters);
            }
            else publish(thread_id, "catalogChanged", parameters);
        }
        if (method == "serverRequest/resolved") {
            const auto key = codex::chat_native_id(parameters.value("requestId"));
            const auto request = m_requests.take(key);
            // Native finish_prompt emits this for both a consumed response and
            // withdrawal. The notification retires authority; it cannot tell
            // which answer, if any, won the native callback.
            publish(thread_id, "resolved", parameters);
            if (request.responder) error(request.responder, request.response_id, "native_dispatch_uncertain");
            return;
        }
        // Native revert cancels every outstanding callback before reloading
        // the thread, even when rich history is already unavailable.
        if (method == "thread/reverted") retire_requests(thread_id);
        auto thread = m_threads.find(thread_id);
        if (thread == m_threads.end() || !thread->available) return;
        if (method == "turn/started" || method == "turn/completed") {
            const auto turn = parameters.value("turn").toObject();
            const auto turn_id = turn.value("id").toString();
            if (method == "turn/started") thread->turn = turn_id;
            else {
                const auto status = turn.value("status").toString();
                const auto state = status == "interrupted" ? "cancelled" : status == "failed" ? "failed" : "complete";
                const auto items = thread->order;
                for (const auto& id : items) {
                    const auto entry = thread->items.value(id);
                    if (entry.turn_id == turn_id && entry.state == "streaming") item(thread_id, turn_id, entry.item, state);
                }
                // Codex reports errors in its terminal, and a confined one has
                // none. As an item each view has it, also one that opens later.
                if (const auto failure = turn.value("error").toObject(); m_guard && !failure.isEmpty()) {
                    item(thread_id, turn_id, {{"id", "error:" + turn_id}, {"type", "turnError"}, {"error", failure}}, state);
                }
                if (m_guard && status == "interrupted") {
                    discard_unshown(turn_id);
                }
                if (thread->turn == turn_id) {
                    turn_over(*thread);
                }
            }
            // A view that learns that the work is over knows how it ended.
            publish(thread_id, "turn", {{"working", !thread->turn.isEmpty()}});
        }
        if (method == "thread/name/updated") {
            thread->metadata.insert("name", parameters.value("threadName"));
        }
        if (method == "thread/reverted") {
            auto pending = m_reverts.find(thread_id);
            if (pending == m_reverts.end() || pending->isEmpty()) {
                invalidate(thread_id, "native_history_changed");
                return;
            }
            const auto before = pending->takeFirst();
            if (pending->isEmpty()) m_reverts.erase(pending);
            bool remove = false;
            const auto order = thread->order;
            for (const auto& id : order) {
                const auto entry = thread->items.value(id);
                remove = remove || entry.turn_id == before;
                if (!remove) continue;
                thread->items.remove(id);
                thread->order.removeOne(id);
            }
            reset_views(thread_id);
            return;
        }
        const auto turn_id = parameters.value("turnId").toString();
        if (method == "item/started") {
            item(thread_id, turn_id, parameters.value("item").toObject(), "streaming");
            return;
        }
        if (method == "item/completed") {
            auto entry = parameters.value("item").toObject();
            const bool was_begun = thread->calls.remove(entry.value("id").toString());
            // Codex says the same of what failed and of what ended with the turn.
            if (thread->interrupting && !was_begun && entry.value("status") == "failed") {
                entry.insert("status", "cancelled");
            }
            item(thread_id, turn_id, entry, "complete");
            if (was_begun) interrupt_when_possible(thread_id);
            return;
        }
        const auto item_id = parameters.value("itemId").toString();
        auto current = thread->items.constFind(item_id);
        if (current == thread->items.cend()) {
            if (method.startsWith("item/") && (method.endsWith("Delta") || method.endsWith("/delta")))
                invalidate(thread_id, "native_item_missing");
            return;
        }
        auto value = current->item;
        const auto delta = parameters.value("delta").toString();
        if (method == "item/agentMessage/delta" || method == "item/plan/delta") {
            value.insert("text", value.value("text").toString() + delta);
        }
        else
        if (method == "item/commandExecution/outputDelta") {
            value.insert("aggregatedOutput", value.value("aggregatedOutput").toString() + delta);
        }
        else
        if (method == "item/reasoning/textDelta" || method == "item/reasoning/summaryTextDelta") {
            const bool summary = method == "item/reasoning/summaryTextDelta";
            const auto field = summary ? "summary" : "content";
            const auto index = parameters.value(summary ? "summaryIndex" : "contentIndex").toInt(-1);
            auto parts = value.value(field).toArray();
            if (index < 0 || index >= 1024) return;
            while (parts.size() <= index) parts.push_back(QString{});
            parts[index] = parts[index].toString() + delta;
            value.insert(field, parts);
        }
        else
        if (method == "item/mcpToolCall/progress") {
            value.insert("progress", parameters.value("message"));
        }
        else return;
        const auto current_turn = current->turn_id;
        const auto current_state = current->state;
        item(thread_id, current_turn, value, current_state);
    }

    bool terminal_receives(const QJsonObject& message) const
    {
        const auto id = message.value("params").toObject().value("threadId").toString();
        const auto thread = m_threads.constFind(id);
        return thread == m_threads.cend() || thread->terminal;
    }

    // Nothing of the message goes further, and what the tool does ends here. The
    // reader of the conversation learns why before the program is gone.
    void end_confined(const QString& tool)
    {
        m_violated = true;
        m_backend.kill();
        const auto threads = m_threads.keys();
        for (const auto& id : threads) {
            publish(id, "unavailable", {{"reason", addon::reason::k_tool_confinement_violated}, {"tool", tool}});
        }
        QTimer::singleShot(k_exit_grace_ms, this, [this] { stop(3); });
    }

    void read_backend()
    {
        if (m_violated) return;
        auto searched = m_input.size();
        m_input += m_backend.readAllStandardOutput();
        for (;;) {
            const auto end = m_input.indexOf('\n', searched);
            if (end < 0) return;
            searched = 0;
            const auto line = end + 1 == m_input.size() ? std::exchange(m_input, {}) : m_input.left(end);
            if (!m_input.isEmpty()) {
                m_input.remove(0, end + 1);
            }
            QJsonParseError failure;
            const auto document = QJsonDocument::fromJson(line, &failure);
            if (failure.error != QJsonParseError::NoError || !document.isObject()) {
                stop(3);
                return;
            }
            auto message = document.object();
            const auto method = message.value("method").toString();
            if (method.isEmpty()) {
                const auto call = m_calls.take(message.value("id").toString());
                if (call.method.isEmpty()) continue;
                if (call.answered) {
                    if (call.method == "thread/inject_items" &&
                        (message.contains("error") || !message.value("result").isObject()))
                    {
                        m_refusal = addon::reason::k_conversation_unavailable;
                        continue;
                    }
                    // A sign-in that Codex cannot check or renew now shows with
                    // the first message.
                    if (message.contains("error") && call.method != "account/read") {
                        give_up("Codex refused " + call.method + ": " +
                            message.value("error").toObject().value("message").toString());
                        return;
                    }
                    call.answered(message.value("result").toObject());
                    continue;
                }
                if (m_guard && call.method == "turn/start") {
                    input_receipt(call.parameters.value("clientUserMessageId").toString(), message);
                }
                if (call.method == "thread/revert" && message.contains("error")) {
                    m_reverts[call.parameters.value("threadId").toString()].removeOne(
                        call.parameters.value("beforeTurnId").toString());
                }
                if (!message.contains("error")) {
                    const auto response = message.value("result").toObject();
                    if (call.terminal && (call.method == "thread/start" || call.method == "thread/resume" ||
                        call.method == "thread/fork"))
                    {
                        seed(response, call);
                        m_initial_applied = true;
                    }
                    if (call.method == "initialize") m_initialized = true;
                }
                if (call.method == "thread/unsubscribe") {
                    const auto id = call.parameters.value("threadId").toString();
                    if (message.value("result").toObject().value("status") == "notLoaded") retire_requests(id);
                    auto thread = m_threads.find(id);
                    if (thread != m_threads.end()) {
                        thread->releasing = false;
                        if (!message.contains("error")) {
                            thread->terminal = false;
                            if (thread->streams.isEmpty()) m_threads.erase(thread);
                        }
                    }
                }
                message.insert("id", call.id);
                send(call.peer, message);
                continue;
            }
            if (m_guard) {
                if (const auto tool = m_guard->violation(message)) {
                    end_confined(*tool);
                    return;
                }
                if (message.contains("id")) {
                    answer(message);
                    continue;
                }
                const auto item = message.value("params").toObject().value("item").toObject();
                // Only Codex's own housekeeping. Nobody has called a tool.
                if (item.value("type") == "contextCompaction") continue;
                if (method == "item/completed" && item.value("type") == "agentMessage") {
                    require_recorded(m_record.add_answer(item));
                }
                if (item.value("type") == "userMessage") {
                    const auto client = item.value("clientId").toString();
                    if (method == "item/started") {
                        auto given = m_given.find(client);
                        if (given != m_given.end()) {
                            given->shown = true;
                        }
                    }
                    if (method == "item/completed") {
                        const auto given = m_given.take(client);
                        require_recorded(!given.parameters.isEmpty() && m_record.add_message(given.parameters));
                    }
                }
            }
            if (message.contains("id")) {
                const auto key = codex::chat_native_id(message.value("id"));
                const auto thread_id = message.value("params").toObject().value("threadId").toString();
                if (key.isEmpty() || m_requests.size() >= 1024) {
                    stop(3);
                    return;
                }
                m_requests.insert(key, {message, thread_id, false, {}, {}});
                publish(thread_id, "request", message);
                if (terminal_receives(message)) send(m_terminal_peer, message);
                continue;
            }
            const bool forward = terminal_receives(message);
            native_event(message);
            if (forward) send(m_terminal_peer, message);
        }
    }

    void retire_requests(const QString& thread_id)
    {
        const auto requests = m_requests.keys();
        for (const auto& id : requests) {
            const auto request = m_requests.value(id);
            if (request.thread_id != thread_id) continue;
            publish(thread_id, "resolved", {{"threadId", thread_id}, {"requestId", request.request.value("id")}});
            if (request.responder) error(request.responder, request.response_id, "native_dispatch_uncertain");
            m_requests.remove(id);
        }
    }

    void invalidate(const QString& thread_id, const QString& reason)
    {
        auto thread = m_threads.find(thread_id);
        if (thread == m_threads.end()) return;
        publish(thread_id, "unavailable", {{"reason", reason}});
        thread->available = false;
        for (const auto& id : thread->streams) m_streams.remove(id);
        thread->streams.clear();
        thread->items.clear();
        thread->order.clear();
        // Account and presentation changes revoke rich
        // authority without proving that the native callback was withdrawn.
        // Preserve the terminal's route and the first-response claim until a
        // native resolution, teardown or revert actually retires that request.
        for (auto& request : m_requests) {
            if (request.thread_id != thread_id || !request.responder) continue;
            error(request.responder, request.response_id, "native_dispatch_uncertain");
            request.responder.clear();
            request.response_id = QJsonValue{};
        }
        if (!thread->terminal && !thread->releasing && !m_stopping && reason != "native_conversation_closed") {
            thread->releasing = true;
            const QJsonObject parameters{{"threadId", thread_id}};
            upstream({{"id", "release"}, {"method", "thread/unsubscribe"}, {"params", parameters}},
                {{}, {}, "thread/unsubscribe", parameters, {}, false});
        }
        // There is no terminal in which a confined conversation could go on.
        if (m_guard) QTimer::singleShot(0, this, [this] { stop(3); });
    }

    void release_stream(const QString& stream_id)
    {
        const auto owner = m_streams.take(stream_id);
        auto thread = m_threads.find(owner.thread_id);
        if (thread == m_threads.end()) return;
        thread->streams.remove(stream_id);
        if (thread->terminal || !thread->streams.isEmpty() || thread->releasing || m_stopping) return;
        thread->releasing = true;
        const QJsonObject parameters{{"threadId", owner.thread_id}};
        upstream({{"id", "release"}, {"method", "thread/unsubscribe"}, {"params", parameters}},
            {{}, {}, "thread/unsubscribe", parameters, {}, false});
    }

    void stop(int code)
    {
        if (m_stopping) return;
        m_stopping = true;
        m_exit_code = code;
        m_server.close();
        QFile::remove(m_registration);
        const auto threads = m_threads.keys();
        for (const auto& id : threads) invalidate(id, "native_runtime_closed");
        m_requests.clear();
        const auto peers = m_peers;
        for (auto* peer : peers) peer->close();
        if (m_terminal.state() != QProcess::NotRunning) m_terminal.terminate();
        if (m_tools) m_tools->close();
        m_backend.closeWriteChannel();
        if (m_backend.state() == QProcess::NotRunning && m_terminal.state() == QProcess::NotRunning) {
            QCoreApplication::exit(code);
            return;
        }
        QTimer::singleShot(k_exit_grace_ms, this, [this] {
            if (m_terminal.state() != QProcess::NotRunning) m_terminal.kill();
            if (m_backend.state() != QProcess::NotRunning) m_backend.kill();
            QCoreApplication::exit(m_exit_code);
        });
    }

    QWebSocketServer m_server;
    QJsonObject m_launch;
    std::optional<Tool_guard> m_guard;
    std::unique_ptr<codex::Host_tools> m_tools;
    Conversation_record m_record;
    // Messages of the person that Codex has not yet put into the confined
    // conversation. One that it drops with an interrupted turn never gets there.
    QHash<QString, Given_input> m_given;
    QJsonObject m_thread;
    QString m_refusal;
    QByteArray m_token;
    QString m_registration;
    QProcess m_backend;
    QProcess m_terminal;
    QPointer<QWebSocket> m_terminal_peer;
    QSet<QWebSocket*> m_peers;
    QMap<QString, thread_entry_t> m_threads;
    QHash<QString, stream_owner_t> m_streams;
    QHash<QString, native_call_t> m_calls;
    QHash<QString, pending_request_t> m_requests;
    QHash<QString, QList<QString>> m_reverts;
    QByteArray m_input;
    std::uint64_t m_next_id = 0;
    bool m_initialized = false;
    bool m_initial_applied = false;
    bool m_stopping = false;
    bool m_violated = false;
    int m_exit_code = 3;
};

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    QJsonParseError failure;
    const auto launch = QJsonDocument::fromJson(qgetenv(codex::k_chat_launch_environment), &failure);
    if (failure.error != QJsonParseError::NoError || !launch.isObject()) return 2;
    Chat_relay relay(launch.object());
    if (!relay.start()) return 3;
    return application.exec();
}
