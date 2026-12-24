#include "codex_confined_fixture.h"

#include <QCoreApplication>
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

void end_turn(const QString& text)
{
    item_event("item/completed", {{"id", "message-1"}, {"type", "agentMessage"}, {"text", text}, {"phase", "final_answer"}});
    output({{"method", "turn/completed"}, {"params", QJsonObject{{"threadId", k_thread}, {"turn", QJsonObject{
        {"id", k_turn}, {"status", "completed"}, {"items", QJsonArray{}}}}}}});
}

void fail_turn(const char* information, int status)
{
    const QJsonObject error{{"message", "The model is not there."},
        {"codexErrorInfo", QJsonObject{{information, QJsonObject{{"httpStatusCode", status}}}}}};
    output({{"method", "turn/completed"}, {"params", QJsonObject{{"threadId", k_thread}, {"turn", QJsonObject{
        {"id", k_turn}, {"status", "failed"}, {"error", error}, {"items", QJsonArray{}}}}}}});
}

// The message names what the model does with it.
void turn(const QString& message)
{
    if (message == "Use a tool of the host") {
        const QJsonObject arguments{{"part", "brake disc"}};
        item_event("item/started", {{"id", "call-1"}, {"type", "dynamicToolCall"}, {"namespace", QJsonValue::Null},
            {"tool", "find_parts"}, {"arguments", arguments}, {"status", "inProgress"}});
        output({{"id", 7}, {"method", "item/tool/call"}, {"params", QJsonObject{{"threadId", k_thread},
            {"turnId", k_turn}, {"callId", "call-1"}, {"namespace", QJsonValue::Null}, {"tool", "find_parts"},
            {"arguments", arguments}}}});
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
    QJsonArray tools;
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
        if (method == "turn/start") {
            answer(message, {{"turn", QJsonObject{{"id", k_turn}, {"status", "inProgress"}, {"items", QJsonArray{}}}}});
            if (provider.isEmpty()) {
                turn(parameters.value("input").toArray().first().toObject().value("text").toString());
            }
            else {
                send_to_model(provider, scenario, tools);
            }
        }
        else
        if (method.isEmpty() && message.value("id") == 7) {
            const auto result = message.value("result").toObject();
            end_turn(result.value("contentItems").toArray().first().toObject().value("text").toString());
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
