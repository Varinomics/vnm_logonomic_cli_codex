#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtTypes>

#include <functional>

class QProcessEnvironment;

namespace codex {

/// The tools of a confined conversation. The relay asks the host's MCP server
/// itself and offers them to Codex as those of its client, so that Codex needs
/// no server of its own.
class Host_tools : public QObject
{
public:
    using Reply_handler = std::function<void(const QJsonObject& reply)>;

    /// `failed` hears once why there are no tools, or none any more.
    Host_tools(
        QStringList                                command,
        const QStringList&                         tools,
        const QProcessEnvironment&                 environment,
        std::function<void(const QString& reason)> failed);
    ~Host_tools() override;

    /// `ready` gets each of the tools as Codex wants a client to describe it.
    void start(std::function<void(const QJsonArray& tools)> ready);
    /// `answered` gets what a client answers when Codex wants to use a tool.
    void call(const QString& tool, const QJsonValue& arguments, Reply_handler answered);
    void close();

private:
    void ask(const QString& method, const QJsonObject& parameters, Reply_handler answered);
    void send(QJsonObject message);
    void list(const QString& cursor);
    void read();
    void fail(const QString& reason);

    QStringList                                m_command;
    QSet<QString>                              m_missing;
    QJsonArray                                 m_tools;
    std::function<void(const QString& reason)> m_failed;
    std::function<void(const QJsonArray&)>     m_ready;
    QProcess                                   m_server;
    QByteArray                                 m_input;
    QHash<qint64, Reply_handler>               m_waiting;
    qint64                                     m_last_id = 0;
};

} // namespace codex
