#include "codex_chat_native_fixture.h"

#include <QCoreApplication>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QNetworkProxy>
#include <QNetworkRequest>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

#include <iostream>
#include <memory>
#include <string>

namespace {

// Native protocol oracle: generated Codex 0.172.0-alpha.2 app-server v2
// schemas, plus stock TUI remote start/unsubscribe sequencing. This fixture
// does not read any provider private chat command or projection implementation.
constexpr const char* k_first = "019933a1-6e43-7102-a520-b3c8294cc763";
constexpr const char* k_second = "019933a1-6e43-7102-a520-b3c8294cc764";

void output(const QJsonObject& value)
{
    std::cout << QJsonDocument(value).toJson(QJsonDocument::Compact).toStdString() << '\n' << std::flush;
}

void event(const char* method, QJsonObject params)
{
    output({{"method", method}, {"params", params}});
}

QJsonObject thread(const QString& id)
{
    QJsonArray items{
        QJsonObject{{"id", "message-user"}, {"type", "userMessage"}, {"clientId", QJsonValue::Null},
            {"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "**Native question**"}, {"text_elements", QJsonArray{}}}}}},
        QJsonObject{{"id", "message-agent"}, {"type", "agentMessage"}, {"text", "Native answer"}, {"phase", "final_answer"}},
        QJsonObject{{"id", "tool-calendar"}, {"type", "mcpToolCall"}, {"server", "codex_apps"},
            {"environmentId", QJsonValue::Null}, {"tool", "calendar_open"}, {"status", "completed"},
            {"arguments", QJsonObject{{"date", "2026-12-08"}}},
            {"appContext", QJsonObject{{"connectorId", "calendar"}, {"linkId", "link-original"}, {"resourceUri", "/calendar/original/open"}}},
            {"mcpAppUi", QJsonObject{{"resourceUri", "ui://calendar/widget"}, {"preferredModelDisplayMode", "inline"}}},
            {"result", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "image"}, {"mimeType", "image/png"},
                {"data", "iVBORw0KGgo="}}}}, {"structuredContent", QJsonObject{{"count", 3}, {"confirmed", false}}},
                {"_meta", QJsonObject{{"display", "calendar"}}}}}, {"error", QJsonValue::Null}}
    };
    return {{"id", id}, {"name", id == k_first ? "First live thread" : "Second live thread"},
        {"historyMode", "legacy"}, {"canAcceptDirectInput", true},
        {"turns", QJsonArray{QJsonObject{{"id", "turn-original"}, {"status", "completed"}, {"items", items}}}}};
}

QJsonObject descriptor(const QString& name, const QString& connector, const QString& link, bool explicit_link)
{
    return {{"name", name}, {"inputSchema", QJsonObject{{"type", "object"}}},
        {"_meta", QJsonObject{{"ui", QJsonObject{{"visibility", QJsonArray{"app"}}}},
            {"connector_id", connector}, {"link_id", link},
            {"_codex_apps", QJsonObject{{"requires_explicit_link_id", explicit_link}}}}}};
}

void approval_request(const QString& id, const QString& thread_id)
{
    output({{"id", id}, {"method", "item/commandExecution/requestApproval"}, {"params", QJsonObject{
        {"threadId", thread_id}, {"turnId", "turn-live"}, {"itemId", "command-" + id}, {"kind", "command"},
        {"startedAtMs", 1}, {"command", "echo approved"}, {"availableDecisions", QJsonArray{"accept", "decline", "cancel"}}}}});
}

QString picture(int number, qsizetype bytes)
{
    auto content = QByteArray(bytes, 'p');
    content.replace(0, 4, QByteArray::number(number).rightJustified(4, '0'));
    return QString::fromLatin1(content.toBase64());
}

// 57 pictures of a mebibyte: of the person, of the model, of a server's tool and
// of a tool of the host. Every one of the four is more than the 8 MiB that a
// conversation may have as text. 300 small ones follow.
void show_pictures(const QString& thread_id)
{
    constexpr qsizetype k_large = 1024 * 1024;
    constexpr qsizetype k_small = 64;
    int number = 0;
    const auto show = [&](const QString& type, QJsonObject item) {
        item.insert("id",   QStringLiteral("picture-%1-%2").arg(type).arg(number));
        item.insert("type", type);
        event("item/completed", {{"threadId", thread_id}, {"turnId", "turn-live"}, {"item", item}});
    };
    const auto tool_pictures = [&](int count, qsizetype bytes) {
        QJsonArray content;
        for (int index = 0; index < count; ++index) {
            content.push_back(QJsonObject{{"type", "image"}, {"mimeType", "image/png"},
                {"data", picture(number++, bytes)}});
        }
        show("mcpToolCall", {{"server", "camera"}, {"tool", "take_picture"}, {"status", "completed"},
            {"arguments", QJsonObject{}}, {"result", QJsonObject{{"content", content}}}, {"error", QJsonValue::Null}});
    };
    QJsonArray attached, given;
    for (int index = 0; index < 10; ++index) {
        attached.push_back(QJsonObject{{"type", "image"},
            {"url", "data:image/png;base64," + picture(number++, k_large)}});
    }
    for (int index = 0; index < 7; ++index) {
        given.push_back(QJsonObject{{"type", "inputImage"},
            {"imageUrl", "data:image/png;base64," + picture(number++, k_large)}});
    }
    show("userMessage",     {{"clientId", QJsonValue::Null}, {"content", attached}});
    show("dynamicToolCall", {{"tool", "show_part"}, {"status", "completed"}, {"arguments", QJsonObject{}},
        {"contentItems", given}, {"success", true}});
    for (int index = 0; index < 10; ++index) {
        show("imageGeneration", {{"status", "completed"}, {"result", picture(number++, k_large)}});
    }
    for (int index = 0; index < 30; ++index) tool_pictures(1, k_large);
    tool_pictures(300, k_small);
    show("agentMessage", {{"text", "These are the pictures."}, {"phase", "final_answer"}});
}

int backend()
{
    int starts = 0;
    int answers = 0;
    QString ended;
    const auto scenario = qEnvironmentVariable("CODEX_FIXTURE_RICH_SCENARIO");
    QHash<QString, QString> callbacks;
    QHash<QString, QString> withdrawn;
    for (std::string line; std::getline(std::cin, line);) {
        const auto request = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
        const auto id = request.value("id");
        const auto method = request.value("method").toString();
        const auto parameters = request.value("params").toObject();
        const bool consumed = method.isEmpty() && callbacks.contains(id.toString());
        QFile log(qEnvironmentVariable("CODEX_FIXTURE_RICH_LOG"));
        if (!log.open(QIODevice::WriteOnly | QIODevice::Append)) return 4;
        auto observed = request;
        observed.insert("nativePid", QCoreApplication::applicationPid());
        if (method.isEmpty()) observed.insert("nativeCallbackConsumed", consumed);
        log.write(QJsonDocument(observed).toJson(QJsonDocument::Compact) + '\n');
        log.close();
        if (method.isEmpty()) {
            const auto thread_id = consumed ? callbacks.take(id.toString()) : withdrawn.take(id.toString());
            if (thread_id.isEmpty()) continue; // Stock ignores a response after callback withdrawal.
            if (id == "approval-rich" && scenario != "withdraw") {
                if (scenario == "runtime") return 0;
                if (scenario == "close" || scenario == "revert") {
                    callbacks.clear();
                    event(scenario == "close" ? "thread/closed" : "thread/reverted", {{"threadId", thread_id}});
                }
                else
                if (scenario == "account") event("account/updated", {
                    {"authMode", QJsonValue::Null}, {"planType", QJsonValue::Null}, {"reason", QJsonValue::Null}});
                else
                if (scenario == "capacity") event("item/started", {{"threadId", thread_id}, {"turnId", "turn-live"},
                    {"item", QJsonObject{{"id", "large-native-item"}, {"type", "agentMessage"},
                        {"text", QString(9 * 1024 * 1024, 'x')}, {"phase", "commentary"}}}});
                else
                if (scenario == "projection") event("item/agentMessage/delta", {{"threadId", thread_id},
                    {"turnId", "turn-live"}, {"itemId", "outside-retained-history"}, {"delta", "native continuation"}});
                // The native answer was consumed, but its resolution has not
                // arrived before the intervening authority/lifetime event.
                continue;
            }
            event("serverRequest/resolved", {{"threadId", thread_id}, {"requestId", id}});
            // The turn has ended, and the report of that is still on its way
            // when the next input is sent.
            if (scenario.isEmpty() && ++answers == 2) ended = thread_id;
            continue;
        }
        if (id.isUndefined()) continue;
        const auto input = parameters.value("input").toArray();
        const auto prompt = input.isEmpty() ? QString{} : input.first().toObject().value("text").toString();
        if (method == "turn/start" && prompt == "Reject") {
            output({{"id", id}, {"error", QJsonObject{{"code", -32602}, {"message", "fixture native input rejected"}}}});
            continue;
        }
        if (method == "turn/start" && prompt.size() > 1024 * 1024) {
            output({{"id", id}, {"error", QJsonObject{{"code", -32602},
                {"message", "Input exceeds the maximum length of 1048576 characters."},
                {"data", QJsonObject{{"input_error_code", "input_too_large"}, {"max_chars", 1024 * 1024},
                    {"actual_chars", prompt.size()}}}}}});
            continue;
        }
        if (!ended.isEmpty() && method == "turn/start") {
            event("turn/completed", {{"threadId", ended},
                {"turn", QJsonObject{{"id", "turn-live"}, {"status", "completed"}, {"items", QJsonArray{}}}}});
            ended.clear();
        }
        QJsonObject result;
        if (method == "initialize") result.insert("userAgent", "stock-protocol-fixture");
        else
        if (method == "thread/start") {
            // Codex stores a thread in pages from its start.
            auto started = thread(++starts == 1 ? k_first : k_second);
            started.insert("historyMode", "paginated");
            result.insert("thread", started);
        }
        else
        if (method == "thread/resume") {
            auto resumed = thread(parameters.value("threadId").toString());
            resumed.insert("historyMode", "paginated");
            result.insert("initialTurnsPage", QJsonObject{{"data", resumed.take("turns")}, {"nextCursor", "earlier"}});
            result.insert("thread", resumed);
        }
        else
        if (method == "thread/unsubscribe") result.insert("status", "unsubscribed");
        else
        if (method == "turn/interrupt") {
            // Model finish_prompt's gap: the callback is gone while the
            // serverRequest/resolved notification has not reached the relay.
            withdrawn.insert("approval-rich", callbacks.take("approval-rich"));
        }
        else
        if (method == "mcpServer/resource/read") {
            result = {{"originCallId", parameters.value("originCallId")}, {"contents", QJsonArray{QJsonObject{
                {"uri", "ui://calendar/widget"}, {"mimeType", "text/html;profile=mcp-app"},
                {"text", "<!doctype html><html><body>Calendar</body></html>"},
                {"_meta", QJsonObject{{"ui", QJsonObject{{"csp", QJsonObject{{"connectDomains", QJsonArray{}}}},
                    {"permissions", QJsonObject{}}}}}}}}}};
        }
        else
        if (method == "mcpServerStatus/list") {
            const QJsonObject tools{
                {"calendar_change", descriptor("calendar_change", "calendar", "", true)},
                {"calendar_same", descriptor("calendar_same", "calendar", "link-original", false)},
                {"calendar_other", descriptor("calendar_other", "calendar", "link-other", false)},
                {"other_app", descriptor("other_app", "other", "link-original", false)}};
            const QJsonObject server{{"name", "codex_apps"}, {"environmentId", QJsonValue::Null},
                {"toolsError", QJsonValue::Null}, {"tools", tools}};
            result = {{"data", QJsonArray{server}}, {"nextCursor", QJsonValue::Null}};
        }
        else
        if (method == "mcpServer/tool/call") {
            result = {{"content", QJsonArray{}}, {"structuredContent", parameters.value("arguments")},
                {"_meta", QJsonObject{{"native", true}}}, {"isError", false}};
        }
        else
        if (method == "turn/start") result = {{"turn", QJsonObject{{"id", "turn-live"}, {"status", "inProgress"}, {"items", QJsonArray{}}}}};
        else {
            output({{"id", id}, {"error", QJsonObject{{"code", -32601}, {"message", "unsupported fixture method"}}}});
            continue;
        }
        output({{"id", id}, {"result", result}});
        if (method != "turn/start") continue;
        const auto thread_id = parameters.value("threadId").toString();
        if (prompt == "Show the pictures") show_pictures(thread_id);
        if (prompt == "Look at these files") {
            // Codex shows a message as it was given it.
            event("item/completed", {{"threadId", thread_id}, {"turnId", "turn-live"}, {"item", QJsonObject{
                {"id", "message-files"}, {"type", "userMessage"}, {"clientId", QJsonValue::Null}, {"content", input}}}});
        }
        if (prompt != "Question") continue;
        event("turn/started", {{"threadId", thread_id}, {"turn", result.value("turn")}});
        if (!scenario.isEmpty()) {
            callbacks.insert("approval-rich", thread_id);
            approval_request("approval-rich", thread_id);
            if (scenario != "withdraw" && scenario != "runtime") {
                callbacks.insert("approval-terminal", thread_id);
                approval_request("approval-terminal", thread_id);
            }
            continue;
        }
        QJsonObject item{{"id", "message-stream"}, {"type", "agentMessage"}, {"text", ""}, {"phase", "commentary"}};
        event("item/started", {{"threadId", thread_id}, {"turnId", "turn-live"}, {"item", item}});
        const QString first = "Typed **stream** Å\n```mermaid\nflowchart TD\n";
        const QString second = "A --> B\n```\n";
        for (const auto& delta : {first, second}) event("item/agentMessage/delta", {
            {"threadId", thread_id}, {"turnId", "turn-live"}, {"itemId", "message-stream"}, {"delta", delta}});
        item.insert("text", first + second);
        event("item/completed", {{"threadId", thread_id}, {"turnId", "turn-live"}, {"item", item}});
        callbacks.insert("approval-original", thread_id);
        approval_request("approval-original", thread_id);
        const QJsonObject properties{{"count", QJsonObject{{"type", "integer"}}},
            {"confirmed", QJsonObject{{"type", "boolean"}}},
            {"tags", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}}}};
        const QJsonObject form{
            {"threadId", thread_id}, {"turnId", "turn-live"}, {"serverName", "calendar"}, {"environmentId", QJsonValue::Null},
            {"mode", "form"}, {"message", "Confirm typed values"}, {"requestedSchema", QJsonObject{{"type", "object"},
                {"properties", properties}}}};
        callbacks.insert("form-original", thread_id);
        output({{"id", "form-original"}, {"method", "mcpServer/elicitation/request"}, {"params", form}});
    }
    return 0;
}

int terminal(int argc, char** argv, const QStringList& arguments)
{
    QCoreApplication application(argc, argv);
    QWebSocket socket;
    socket.setProxy(QNetworkProxy::NoProxy);
    const auto remote = arguments.indexOf("--remote");
    const auto token = arguments.indexOf("--remote-auth-token-env");
    if (remote < 0 || token < 0) return 3;
    const QUrl endpoint(arguments.value(remote + 1));
    // Stock resolve_remote_addr accepts a WebSocket origin, not a routed path.
    if (endpoint.scheme() != "ws" || endpoint.host() != "127.0.0.1" || endpoint.port() <= 0 ||
        (!endpoint.path().isEmpty() && endpoint.path() != "/") || endpoint.hasQuery() || endpoint.hasFragment())
    {
        std::cerr << "native terminal requires a loopback WebSocket origin\n";
        return 3;
    }
    QString current;
    auto send = [&](const QJsonObject& value) {
        socket.sendTextMessage(QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact)));
    };
    QObject::connect(&socket, &QWebSocket::connected, &application, [&] {
        send({{"id", "terminal-initialize"}, {"method", "initialize"}, {"params", QJsonObject{
            {"clientInfo", QJsonObject{{"name", "codex_tui"}, {"version", "fixture"}}},
            {"capabilities", QJsonObject{{"experimentalApi", true}}}}}});
    });
    QObject::connect(&socket, &QWebSocket::textMessageReceived, &application, [&](const QString& text) {
        const auto message = QJsonDocument::fromJson(text.toUtf8()).object();
        if (message.value("id") == "terminal-initialize" && message.contains("result")) {
            send({{"method", "initialized"}, {"params", QJsonObject{}}});
            send({{"id", "terminal-start"}, {"method", "thread/start"}, {"params", QJsonObject{}}});
        }
        else
        if (message.value("id") == "terminal-unsubscribe" && message.contains("result")) {
            send({{"id", "terminal-start"}, {"method", "thread/start"}, {"params", QJsonObject{}}});
        }
        else
        if (message.value("id") == "terminal-start" && message.contains("result")) {
            current = message.value("result").toObject().value("thread").toObject().value("id").toString();
            std::cout << "ready:" << current.toStdString() << '\n' << std::flush;
        }
        else
        if (message.value("method") == "serverRequest/resolved") {
            std::cout << "resolved:" << message.value("params").toObject().value("requestId").toString().toStdString() << '\n' << std::flush;
        }
        else
        if (message.value("id") == "terminal-interrupt" && message.contains("result")) {
            std::cout << "withdrawal:ready\n" << std::flush;
        }
        else
        if (message.value("id") == "terminal-check" && message.contains("result")) {
            std::cout << "terminal:checked\n" << std::flush;
        }
    });
    QObject::connect(&socket, &QWebSocket::disconnected, &application, &QCoreApplication::quit);
    QNetworkRequest request(endpoint);
    request.setRawHeader("Authorization", "Bearer " + qgetenv(arguments.value(token + 1).toUtf8().constData()));
    socket.open(request);
    auto input = std::unique_ptr<QThread>(QThread::create([&] {
        for (std::string line; std::getline(std::cin, line);) {
            QMetaObject::invokeMethod(&application, [&, line] {
                if (line == "switch") send({{"id", "terminal-unsubscribe"}, {"method", "thread/unsubscribe"},
                    {"params", QJsonObject{{"threadId", current}}}});
                else
                if (line == "resume") send({{"id", "terminal-start"}, {"method", "thread/resume"},
                    {"params", QJsonObject{{"threadId", k_second}, {"excludeTurns", true}}}});
                else
                if (line == "answer") send({{"id", "approval-original"}, {"result", QJsonObject{{"decision", "accept"}}}});
                else
                if (line == "withdraw") send({{"id", "terminal-interrupt"}, {"method", "turn/interrupt"},
                    {"params", QJsonObject{{"threadId", current}, {"turnId", "turn-live"}}}});
                else
                if (line == "answer-pending") {
                    for (const auto* id : {"approval-rich", "approval-terminal", "approval-terminal"}) {
                        send({{"id", id}, {"result", QJsonObject{{"decision", "accept"}}}});
                    }
                    // This native RPC follows the answers on the same socket;
                    // its reply is a barrier for the fixture's upstream log.
                    send({{"id", "terminal-check"}, {"method", "mcpServerStatus/list"}, {"params", QJsonObject{}}});
                }
                else
                if (line == "quit") application.quit();
            }, Qt::QueuedConnection);
            if (line == "quit") return;
        }
        QMetaObject::invokeMethod(&application, &QCoreApplication::quit, Qt::QueuedConnection);
    }));
    input->start();
    const auto result = application.exec();
    if (input->isRunning()) input->requestInterruption();
    // The test owns stdin and closes it with quit before normal fixture exit.
    input->wait(1000);
    if (input->isRunning()) input.release();
    return result;
}

} // namespace

std::optional<int> codex_chat_native_fixture(int argc, char** argv)
{
    if (qEnvironmentVariableIsEmpty("CODEX_FIXTURE_RICH_CHAT")) return {};
    QStringList arguments;
    for (int index = 0; index < argc; ++index) arguments.push_back(QString::fromUtf8(argv[index]));
    if (arguments.contains("--help")) return {};
    if (arguments.contains("--remote")) return terminal(argc, argv, arguments);
    if (arguments.contains("app-server") && arguments.contains("--listen")) return backend();
    return {};
}
