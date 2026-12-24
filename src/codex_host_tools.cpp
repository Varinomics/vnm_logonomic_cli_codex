#include "codex_host_tools.h"

#include <QJsonDocument>
#include <QProcessEnvironment>

#include <utility>

namespace codex {
namespace {

QString compact(const QJsonObject& value)
{
    return QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact));
}

// Codex takes texts and pictures from its client. Anything else reaches the
// model as the server wrote it.
QJsonObject client_answer(const QJsonObject& reply)
{
    const auto error  = reply.value("error").toObject();
    const auto result = reply.value("result").toObject();
    QJsonArray content;
    const auto add_text = [&content](const QString& text) {
        content.push_back(QJsonObject{{"type", "inputText"}, {"text", text}});
    };
    for (const auto& value : result.value("content").toArray()) {
        const auto part = value.toObject();
        const auto type = part.value("type").toString();
        if (type == "text") {
            add_text(part.value("text").toString());
        }
        else
        if (type == "image") {
            content.push_back(QJsonObject{{"type", "inputImage"}, {"imageUrl",
                "data:" + part.value("mimeType").toString() + ";base64," + part.value("data").toString()}});
        }
        else {
            add_text(compact(part));
        }
    }
    if (content.isEmpty() && result.contains("structuredContent")) {
        add_text(compact(result.value("structuredContent").toObject()));
    }
    if (!error.isEmpty()) {
        add_text(error.value("message").toString());
    }
    return {{"contentItems", content}, {"success", error.isEmpty() && !result.value("isError").toBool()}};
}

} // namespace

Host_tools::Host_tools(
    QStringList                                command,
    const QStringList&                         tools,
    const QProcessEnvironment&                 environment,
    std::function<void(const QString& reason)> failed)
:
    m_command(std::move(command)),
    m_missing(tools.begin(), tools.end()),
    m_failed(std::move(failed))
{
    m_server.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    m_server.setProcessEnvironment(environment);
    connect(&m_server, &QProcess::readyReadStandardOutput, this, [this] { read(); });
    connect(&m_server, &QProcess::finished, this, [this] { fail("The host's server has ended."); });
    connect(&m_server, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) fail("The host's server did not start: " + m_server.errorString());
    });
}

Host_tools::~Host_tools()
{
    m_server.disconnect(this);
    if (m_server.state() != QProcess::NotRunning) {
        m_server.kill();
        m_server.waitForFinished();
    }
}

void Host_tools::start(std::function<void(const QJsonArray& tools)> ready)
{
    m_ready = std::move(ready);
    m_server.start(m_command.front(), m_command.mid(1));
    ask("initialize",
        {
            {"protocolVersion", "2025-06-18"},
            {"capabilities",    QJsonObject{}},
            {"clientInfo",      QJsonObject{{"name", "logonomic"}, {"version", "0"}}},
        },
        [this](const QJsonObject& reply) {
            if (reply.contains("error")) {
                fail("The host's server refused to begin: " + compact(reply));
                return;
            }
            send({{"method", "notifications/initialized"}});
            list({});
        });
}

void Host_tools::call(const QString& tool, const QJsonValue& arguments, Reply_handler answered)
{
    ask("tools/call", {{"name", tool}, {"arguments", arguments}},
        [answered = std::move(answered)](const QJsonObject& reply) { answered(client_answer(reply)); });
}

// The server ends when nobody can ask it any more.
void Host_tools::close()
{
    m_server.disconnect(this);
    m_server.closeWriteChannel();
}

void Host_tools::ask(const QString& method, const QJsonObject& parameters, Reply_handler answered)
{
    const auto id = ++m_last_id;
    m_waiting.insert(id, std::move(answered));
    send({{"id", id}, {"method", method}, {"params", parameters}});
}

void Host_tools::send(QJsonObject message)
{
    message.insert("jsonrpc", "2.0");
    m_server.write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
}

void Host_tools::list(const QString& cursor)
{
    ask("tools/list", cursor.isEmpty() ? QJsonObject{} : QJsonObject{{"cursor", cursor}},
        [this](const QJsonObject& reply) {
            const auto result = reply.value("result").toObject();
            for (const auto& value : result.value("tools").toArray()) {
                const auto tool = value.toObject();
                if (!m_missing.remove(tool.value("name").toString())) continue;
                m_tools.push_back(QJsonObject{
                    {"type",        "function"},
                    {"name",        tool.value("name")},
                    {"description", tool.value("description").toString()},
                    {"inputSchema", tool.value("inputSchema")},
                });
            }
            const auto next = result.value("nextCursor").toString();
            if (m_missing.isEmpty()) {
                m_ready(m_tools);
            }
            else
            if (!next.isEmpty()) {
                list(next);
            }
            else {
                fail("The host's server does not have the tool " + *m_missing.cbegin() + '.');
            }
        });
}

void Host_tools::read()
{
    m_input += m_server.readAllStandardOutput();
    for (qsizetype end; (end = m_input.indexOf('\n')) >= 0;) {
        const auto message = QJsonDocument::fromJson(m_input.left(end)).object();
        m_input.remove(0, end + 1);
        const auto id = message.value("id");
        if (!message.contains("method")) {
            if (const auto answered = m_waiting.take(id.toInteger())) answered(message);
        }
        else
        if (message.contains("id")) {
            // A client that offers nothing has only this to answer.
            send(message.value("method") == "ping"
                ? QJsonObject{{"id", id}, {"result", QJsonObject{}}}
                : QJsonObject{{"id", id}, {"error", QJsonObject{{"code", -32601}, {"message", "Not offered."}}}});
        }
    }
}

void Host_tools::fail(const QString& reason)
{
    close();
    m_failed(reason);
}

} // namespace codex
