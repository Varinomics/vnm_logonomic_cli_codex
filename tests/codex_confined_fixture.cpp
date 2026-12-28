#include "codex_confined_fixture.h"

#include <QCoreApplication>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>
#include <QUrl>

#include <iostream>
#include <string>

namespace {

// Oracle: app-server-protocol v2 and the tests of Codex 0.179.0. The confined
// conversations with the real program are among the tests of vnm_framework.
constexpr const char* k_thread = "019933a1-6e43-7102-a520-b3c8294cc763";
constexpr const char* k_turn   = "turn-1";

QByteArray encoded(const QJsonObject& value)
{
    return QJsonDocument(value).toJson(QJsonDocument::Compact);
}

void output(const QJsonObject& value)
{
    std::cout << encoded(value).constData() << '\n' << std::flush;
}

void answer(const QJsonObject& request, const QJsonObject& result)
{
    output({{"jsonrpc", "2.0"}, {"id", request.value("id")}, {"result", result}});
}

QJsonObject function(const QJsonValue& name)
{
    return {{"type", "function"}, {"name", name}};
}

int host_server()
{
    for (std::string line; std::getline(std::cin, line);) {
        const auto request    = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
        const auto method     = request.value("method").toString();
        const auto parameters = request.value("params").toObject();
        if (method == "initialize") {
            answer(request, {{"protocolVersion", parameters.value("protocolVersion")}});
        }
        else
        if (method == "tools/list") {
            const auto tool = [](const char* name) {
                return QJsonObject{{"name", name}, {"inputSchema", QJsonObject{{"type", "object"}}}};
            };
            answer(request, {{"tools", QJsonArray{tool("find_parts"), tool("propose-order"), tool("not_for_the_model")}}});
        }
        else
        if (method == "tools/call") {
            if (qEnvironmentVariable("CODEX_FIXTURE_CONFINED") == "restore") {
                QFile call("tool-invocation");
                if (!call.open(QIODevice::WriteOnly)) return 4;
            }
            const auto part = parameters.value("arguments").toObject().value("part").toString();
            answer(request, {{"content", QJsonArray{QJsonObject{
                {"type", "text"}, {"text", parameters.value("name").toString() + ": " + part + " is on shelf 7"}}}}});
        }
    }
    return 0;
}

// What Codex sends a model, with the tools it offers.
void send_to_model(const QString& address, const QString& scenario, const QJsonArray& host_tools)
{
    auto tools = host_tools;
    if (scenario == "own-tool")          tools.push_back(function("exec_command"));
    if (scenario == "own-provider-tool") tools.push_back(QJsonObject{{"type", "web_search"}});
    QJsonObject message{{"tools", tools}};
    if (scenario == "tools-in-conversation") {
        const QJsonObject functions{{"type", "namespace"}, {"name", "functions"}, {"tools", tools}};
        message = {{"input", QJsonArray{QJsonObject{{"type", "additional_tools"}, {"tools", QJsonArray{functions}}}}}};
    }
    const auto body = encoded(message);
    const QUrl url(address + "/responses");
    QTcpSocket provider;
    provider.connectToHost(QHostAddress(url.host()), static_cast<quint16>(url.port()));
    provider.write("POST " + url.path().toUtf8() + " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Content-Type: application/json\r\nAuthorization: Bearer " + qgetenv("VNM_CODEX_OFFER_TOKEN") +
        "\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    provider.waitForReadyRead();
}

void item_event(const char* method, const QJsonObject& item)
{
    output({{"method", method}, {"params", QJsonObject{{"threadId", k_thread}, {"turnId", k_turn}, {"item", item}}}});
}

void turn_event(const char* method, const char* status)
{
    output({{"method", method}, {"params", QJsonObject{{"threadId", k_thread}, {"turn", QJsonObject{
        {"id", k_turn}, {"status", status}, {"items", QJsonArray{}}}}}}});
}

void end_turn(const QString& text)
{
    item_event("item/completed", {{"id", "message-1"}, {"type", "agentMessage"}, {"text", text}, {"phase", "final_answer"}});
    turn_event("turn/completed", "completed");
}

void begin_call(int request, const char* tool)
{
    const QJsonObject arguments{{"part", "brake disc"}};
    const auto call = QStringLiteral("call-%1").arg(request);
    item_event("item/started", {{"id", call}, {"type", "dynamicToolCall"}, {"namespace", QJsonValue::Null},
        {"tool", tool}, {"arguments", arguments}, {"status", "inProgress"}});
    output({{"id", request}, {"method", "item/tool/call"}, {"params", QJsonObject{{"threadId", k_thread},
        {"turnId", k_turn}, {"callId", call}, {"namespace", QJsonValue::Null}, {"tool", tool},
        {"arguments", arguments}}}});
}

void end_call(int request, const char* tool, const QJsonObject& result)
{
    const bool success = result.value("success").toBool();
    item_event("item/completed", {{"id", QStringLiteral("call-%1").arg(request)}, {"type", "dynamicToolCall"},
        {"namespace", QJsonValue::Null}, {"tool", tool}, {"arguments", QJsonObject{{"part", "brake disc"}}},
        {"status", success ? "completed" : "failed"}, {"success", success},
        {"contentItems", result.value("contentItems")}});
}

void fail_turn(const char* information, int status)
{
    const QJsonObject error{{"message", "The model is not there."},
        {"codexErrorInfo", QJsonObject{{information, QJsonObject{{"httpStatusCode", status}}}}}};
    output({{"method", "turn/completed"}, {"params", QJsonObject{{"threadId", k_thread}, {"turn", QJsonObject{
        {"id", k_turn}, {"status", "failed"}, {"error", error}, {"items", QJsonArray{}}}}}}});
}

// The message names what the model does with it.
void turn(const QString& message, const QJsonArray& earlier)
{
    if (message == "Repeat what was said") {
        end_turn(QString::fromUtf8(QJsonDocument(earlier).toJson(QJsonDocument::Compact)));
    }
    else
    if (message == "Read the plan") {
        end_turn(QString(9 * 1024 * 1024, 'x'));
    }
    else
    if (message == "Use a tool of the host") {
        begin_call(1, "find_parts");
    }
    else
    if (message == "Thank you") {
        end_turn("You are welcome.");
    }
    else
    if (message == "Call another tool") {
        output({{"id", 7}, {"method", "item/tool/call"}, {"params", QJsonObject{{"threadId", k_thread},
            {"turnId", k_turn}, {"callId", "call-1"}, {"tool", "not_for_the_model"}, {"arguments", QJsonObject{}}}}});
    }
    else
    if (message == "Run a command") {
        item_event("item/started",
            {{"id", "call-1"}, {"type", "commandExecution"}, {"command", "whoami"}, {"status", "inProgress"}});
    }
    else
    if (message == "Ask for a command") {
        output({{"id", 7}, {"method", "item/commandExecution/requestApproval"}, {"params", QJsonObject{
            {"threadId", k_thread}, {"turnId", k_turn}, {"itemId", "call-1"}, {"command", "whoami"}}}});
    }
    else
    if (message == "Fail") {
        fail_turn("responseStreamConnectionFailed", 404);
    }
    else
    if (message == "Fail for the key") {
        fail_turn("responseStreamConnectionFailed", 401);
    }
}

int confined_codex(const QStringList& arguments, const QString& scenario)
{
    // Codex speaks to the provider that its arguments name, and otherwise to
    // that of the person, which does not exist here.
    QString provider;
    const QString address = "base_url=\"";
    for (const auto& argument : arguments) {
        const auto found = argument.indexOf(address);
        if (found >= 0) provider = argument.mid(found + address.size()).section('"', 0, 0);
    }
    QJsonArray  tools;
    QJsonArray  earlier;
    // Of two calls the first is over only after the answer to the second.
    bool        two_calls  = false;
    bool        first_over = false;
    QJsonObject first_result;
    QJsonObject interrupt;
    QJsonObject delayed;
    for (std::string line; std::getline(std::cin, line);) {
        const auto message    = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
        const auto method     = message.value("method").toString();
        const auto parameters = message.value("params").toObject();
        if (method == "initialize") {
            answer(message, {{"userAgent", "confined-fixture"}});
        }
        else
        if (method == "account/read") {
            const auto account = scenario == "signed-out" ? QJsonValue() : QJsonObject{{"type", "chatgpt"}};
            answer(message, {{"account", account}, {"requiresOpenaiAuth", true}});
        }
        else
        if (method == "thread/start") {
            const bool isolated = parameters.value("isolatedDynamicTools").toBool() && scenario != "not-isolated";
            for (const auto& tool : parameters.value("dynamicTools").toArray()) {
                tools.push_back(function(tool.toObject().value("name")));
            }
            QJsonObject result{{"thread", QJsonObject{{"id", k_thread}, {"ephemeral", parameters.value("ephemeral")},
                {"historyMode", "legacy"}, {"canAcceptDirectInput", true}, {"turns", QJsonArray{}}}}};
            if (isolated) result.insert("isolatedDynamicTools", true);
            answer(message, result);
        }
        else
        if (method == "thread/inject_items") {
            if (scenario == "refuse-history") {
                output({{"id", message.value("id")}, {"error", QJsonObject{
                    {"code", -32602}, {"message", "The history was refused."}}}});
                continue;
            }
            earlier = parameters.value("items").toArray();
            if (scenario == "inspect-history") {
                QFile received("injected.json");
                const auto bytes = QJsonDocument(earlier).toJson(QJsonDocument::Compact);
                if (!received.open(QIODevice::WriteOnly) || received.write(bytes) != bytes.size()) {
                    return 4;
                }
            }
            answer(message, {});
        }
        else
        if (method == "turn/start") {
            const auto text = parameters.value("input").toArray().first().toObject().value("text").toString();
            const auto client = parameters.value("clientUserMessageId");
            const QJsonObject question{{"id", client}, {"type", "userMessage"}, {"clientId", client},
                {"content", parameters.value("input")}};
            if (!interrupt.isEmpty()) {
                // The next input crossed the notification that the previous turn ended.
                turn_event("turn/completed", "interrupted");
                answer(interrupt, {});
                interrupt = {};
                const QJsonObject next{{"id", "turn-2"}, {"status", "inProgress"}, {"items", QJsonArray{}}};
                answer(message, {{"turn", next}});
                output({{"method", "turn/started"}, {"params", QJsonObject{{"threadId", k_thread}, {"turn", next}}}});
                output({{"method", "item/completed"}, {"params", QJsonObject{
                    {"threadId", k_thread}, {"turnId", "turn-2"}, {"item", question}}}});
                continue;
            }
            if (text == "Already on the stand") item_event("item/completed", question);
            answer(message, {{"turn", QJsonObject{{"id", k_turn}, {"status", "inProgress"}, {"items", QJsonArray{}}}}});
            if (!provider.isEmpty()) {
                send_to_model(provider, scenario, tools);
            }
            else
            if (text == "The front wheel") {
                // Both views join a running answer. The first message reaches
                // the model once, after Codex has accepted the second.
                if (!delayed.isEmpty()) {
                    return 4;
                }
                delayed = question;
            }
            else
            if (text == "The back wheel") {
                if (delayed.isEmpty()) {
                    return 4;
                }
                item_event("item/completed", delayed);
                delayed = {};
            }
            else
            if (text == "Another picture" || text == "Already on the stand") {
                // Both inputs joined the answer. Only one was shown before the interruption.
                continue;
            }
            else
            if (text == "And order one") {
                // Taken into the turn. It is no item until the model gets it.
                begin_call(2, "propose-order");
            }
            else {
                turn_event("turn/started", "inProgress");
                item_event("item/completed", question);
                two_calls = text == "Use two tools of the host";
                if (two_calls) begin_call(1, "find_parts");
                else turn(text, earlier);
            }
        }
        else
        if (method == "turn/interrupt") {
            if (scenario == "crossing") {
                interrupt = message;
                continue;
            }
            if (first_over || scenario == "joined") turn_event("turn/completed", "interrupted");
            else end_turn("The model does not know what the first tool has done.");
            answer(message, {});
        }
        else
        if (method.isEmpty() && message.value("id") == 1) {
            first_result = message.value("result").toObject();
            if (!two_calls) {
                end_call(1, "find_parts", first_result);
                end_turn(first_result.value("contentItems").toArray().first().toObject().value("text").toString());
            }
        }
        else
        if (method.isEmpty() && message.value("id") == 2) {
            end_call(2, "propose-order", message.value("result").toObject());
            first_over = true;
            end_call(1, "find_parts", first_result);
        }
    }
    return 0;
}

} // namespace

std::optional<int> codex_confined_fixture(int argc, char** argv)
{
    QStringList arguments;
    for (int index = 0; index < argc; ++index) arguments.push_back(QString::fromUtf8(argv[index]));
    const bool is_server = arguments.contains("--fixture-host-server");
    if (!is_server && (!qEnvironmentVariableIsSet("CODEX_FIXTURE_CONFINED") || !arguments.contains("app-server"))) {
        return {};
    }
    QCoreApplication application(argc, argv);
    return is_server ? host_server() : confined_codex(arguments, qEnvironmentVariable("CODEX_FIXTURE_CONFINED"));
}
