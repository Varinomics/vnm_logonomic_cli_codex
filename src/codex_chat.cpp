#include "codex_chat.h"

#include "codex_chat_connection.h"
#include "codex_chat_native.h"

#include <logonomic_cli_addon/ids.h>
#include <logonomic_cli_addon/json_utilities.h>
#include <logonomic_cli_addon/session_chat.h>
#include <logonomic_cli_addon/session_chat_channel.h>

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QMimeDatabase>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <utility>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
using Record = addon::Session_chat_record;
using Kind = addon::Session_chat_record_kind;
using State = addon::Session_chat_record_state;
using Mutation = addon::Session_chat_mutation_result;
using Disposition = addon::Session_chat_disposition;

// A resource is measured in raw bytes. Its data URL, name and other resources
// in the conversation do not contribute to this limit.
constexpr qint64 k_resource_bytes = addon::k_max_session_chat_resource_bytes;

const char* read_media_file(QFile& file, QByteArray& bytes)
{
    if (!QFileInfo(file).isAbsolute() || !file.open(QIODevice::ReadOnly)) {
        return "native_input_file_unavailable";
    }
    const auto size = file.size();
    if (size < 0) {
        return "native_input_file_unavailable";
    }
    if (size > k_resource_bytes) {
        return addon::reason::k_payload_too_large;
    }
    // Detect a file growing during the read without reserving the entire
    // resource allowance for every small attachment.
    bytes = file.read(size + 1);
    if (file.error() != QFileDevice::NoError) {
        return "native_input_file_unavailable";
    }
    if (bytes.size() > k_resource_bytes) {
        return addon::reason::k_payload_too_large;
    }
    return bytes.size() == size && file.atEnd() ? nullptr : "native_input_file_unavailable";
}

QJsonObject media_detail(QJsonObject part)
{
    if (part.value("data").isString()) {
        part.remove("data");
    }
    for (const auto* name : {"url", "imageUrl", "audioUrl"}) {
        if (part.value(name).toString().startsWith("data:")) {
            part.remove(name);
        }
    }
    return part;
}

QJsonObject tool_result_detail(QJsonObject result)
{
    auto content = result.value("content").toArray();
    for (auto part : content) {
        if (part.isObject()) {
            part = media_detail(part.toObject());
        }
    }
    if (!content.isEmpty()) {
        result.insert("content", content);
    }
    return result;
}

QJsonObject native_object(const addon::Json_value& value)
{
    return QJsonDocument::fromJson(QByteArray::fromStdString(addon::serialize_json(value))).object();
}

addon::Json_value contract_object(const QJsonObject& value)
{
    const auto bytes = QJsonDocument(value).toJson(QJsonDocument::Compact);
    addon::Json_parse_limits limits;
    limits.max_bytes        = bytes.size();
    limits.max_string_bytes = bytes.size();
    return addon::parse_json(std::string_view(bytes.constData(), bytes.size()), limits, nullptr)
        .value_or(addon::Json_value::object());
}

std::string identifier(const QString& prefix, const QByteArray& value)
{
    return (prefix + QCryptographicHash::hash(value, QCryptographicHash::Sha256).toHex()).toStdString();
}

std::string bounded_label(const QString& value)
{
    auto text = value;
    while (text.toUtf8().size() > static_cast<qsizetype>(addon::k_max_session_chat_label_bytes)) text.chop(1);
    return text.toStdString();
}

Mutation unavailable(const char* reason = "native_stream_unavailable")
{
    return {Disposition::UNAVAILABLE, reason, {}, addon::Json_value::object(), {}};
}

Mutation rejected(const char* reason)
{
    return {Disposition::REJECTED, reason, {}, addon::Json_value::object(), {}};
}

Mutation outcome(const chat_native_reply_t& reply, const std::string& receipt)
{
    if (reply.result) return {Disposition::ACCEPTED, {}, receipt, addon::Json_value::object(), {}};
    if (reply.rejected && reply.reason == addon::reason::k_payload_too_large) {
        return {Disposition::REJECTED, reply.reason, {}, addon::Json_value::object(), {}};
    }
    return {reply.rejected ? Disposition::REJECTED : reply.dispatched ? Disposition::UNCERTAIN : Disposition::UNAVAILABLE,
        reply.rejected ? "native_request_rejected" : reply.dispatched ? "native_dispatch_uncertain" : "native_transport_unavailable",
        {}, addon::Json_value::object(), {}};
}

std::vector<addon::Session_chat_feature> native_features()
{
    std::vector<addon::Session_chat_feature> features;
    for (const auto* id : {"text", "markdown", "reasoning", "tools", "image", "audio", "file",
        "input_text", "input_image", "input_audio", "approval", "form", "choice", "url", "resources", "widgets"})
    {
        features.push_back({id, true, {}});
    }
    features.push_back({"video", false, "native_video_unavailable"});
    features.push_back({"input_file", false, "native_file_input_unavailable"});
    return features;
}

QJsonArray approval_decisions(const QString& method, const QJsonObject& parameters)
{
    if (method == "item/permissions/requestApproval") {
        auto permissions = parameters.value("permissions").toObject();
        for (const auto* key : {"network", "fileSystem"}) {
            if (permissions.value(key).isNull()) permissions.remove(key);
        }
        return {QJsonObject{{"permissions", permissions}, {"scope", "turn"}},
            QJsonObject{{"permissions", permissions}, {"scope", "session"}},
            QJsonObject{{"permissions", QJsonObject{}}, {"scope", "turn"}}};
    }
    auto decisions = parameters.value("availableDecisions").toArray();
    if (decisions.isEmpty()) {
        decisions = {"accept", "acceptForSession", "decline", "cancel"};
        if (parameters.value("kind") == "humanCommand") decisions = {"accept", "decline", "cancel"};
    }
    return decisions;
}

// The provider did not take the key. A 403 does not say so: providers also
// answer it to a key that may not use this model, and to a message.
bool key_refused(const QJsonObject& turn_error)
{
    const auto information = turn_error.value("codexErrorInfo");
    if (information == "unauthorized") return true;
    const auto details = information.toObject();
    return std::any_of(details.begin(), details.end(), [](const QJsonValue& detail) {
        return detail.toObject().value("httpStatusCode").toInt() == 401;
    });
}

// What a person needs to know of a failed turn: the provider's own sentence,
// else Codex's, else Codex's name of the error. Codex puts the status before the
// provider's answer and the address behind it. Answers can hold dumps of data,
// and addresses in them the key.
QString error_sentence(const QJsonObject& turn_error)
{
    static const QRegularExpression status(R"(^unexpected status \d+ [^:]*: )");
    static const QRegularExpression origin(R"((?:, (?:url|cf-ray|request id|auth error|auth error code): [^,]*)+$)");
    static const QRegularExpression dump(R"(\{\s*["']|<[!/a-z])", QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression address(R"((https?://)(?:[^\s/@]*@)?([^\s?#"'<>]*)[^\s"'<>]*)");
    static const QRegularExpression separators(R"([\s:([-]+$)");
    const auto message  = turn_error.value("message").toString().remove(status).remove(origin);
    const auto document = QJsonDocument::fromJson(message.toUtf8());
    const auto answer   = document.isArray() ? document.array().at(0).toObject() : document.object();
    for (const auto& candidate : {answer.value("error").toObject().value("message"), answer.value("error"),
             answer.value("message"), answer.value("detail"), QJsonValue(message)})
    {
        const auto sentence = candidate.toString().section(dump, 0, 0).trimmed().section('\n', 0, 0)
            .replace(address, "\\1\\2").remove(separators);
        if (!sentence.isEmpty()) return sentence;
    }
    const auto information = turn_error.value("codexErrorInfo");
    return information.toString(information.toObject().keys().value(0));
}

struct request_entry_t
{
    QJsonObject native;
    addon::Session_chat_pending_request projected;
};

struct widget_entry_t
{
    Record record;
    QJsonObject origin;
    QJsonObject tools;
    QJsonObject data;
};

/// Projection and native authority for one explicitly selected live conversation.
/// Native events are serialized by Chat_connection. Mutations may arrive on
/// adapter workers; the state lock never spans a native request or close.
class Chat_stream : public std::enable_shared_from_this<Chat_stream>
{
public:
    addon::Session_chat_target target;
    std::string target_key;
    std::string conversation_id;
    bool reports_activity = false;
    std::shared_ptr<addon::Session_chat_channel> channel;
    std::unique_ptr<Chat_connection> connection;
    std::atomic_bool opened = false;

    void start(const std::string& stream_id)
    {
        const auto weak = weak_from_this();
        channel = std::make_shared<addon::Session_chat_channel>(stream_id,
            addon::Session_chat_channel::Handlers{
                [weak](auto& context, const auto& request) {
                    const auto stream = weak.lock();
                    return stream ? stream->submit(context, request) : unavailable();
                },
                [weak](auto& context, const auto& request) {
                    const auto stream = weak.lock();
                    return stream ? stream->respond(context, request) : unavailable();
                },
                [weak](auto& context, const auto& request) {
                    const auto stream = weak.lock();
                    return stream ? stream->app_action(context, request) : unavailable();
                },
                [weak](auto& context, const auto& request) {
                    const auto stream = weak.lock();
                    return stream ? stream->interrupt(context, request) : unavailable();
                }});
        channel->set_features(native_features());
        connection = std::make_unique<Chat_connection>(target.binding, [weak](const auto& event) {
            if (const auto stream = weak.lock()) stream->event(event);
        });
    }

    bool initialize()
    {
        std::lock_guard guard(m_mutex);
        if (channel->closed() || !m_available) {
            return false;
        }
        opened = true;
        return true;
    }

    addon::Session_chat_open_result result()
    {
        std::lock_guard guard(m_mutex);
        return {m_available, m_available ? "" : "native_stream_unavailable", channel->stream_id(),
            conversation_id, bounded_label(m_title), native_features(), m_available && m_input_refusal.empty(),
            m_available ? m_input_refusal : "native_stream_unavailable"};
    }

    void close()
    {
        channel->close();
        // Disconnect releases exactly this rich holder at the native relay.
        if (connection) connection->close();
    }

private:
    void fail(const char* reason)
    {
        m_available = false;
        m_history_items.clear();
        m_history_requests.clear();
        channel->invalidate(reason);
    }

    std::optional<addon::Session_chat_resource> resource(const QByteArray& bytes, const QString& mime)
    {
        QCryptographicHash digest(QCryptographicHash::Sha256);
        digest.addData(mime.toUtf8() + '\0');
        digest.addData(bytes);
        const auto key = "resource:" + digest.result().toHex().toStdString();
        const auto found = m_resources.find(key);
        if (found != m_resources.end()) return found->second;
        // The same content has the same version in every view.
        addon::Session_chat_resource reference{addon::random_nonce_hex(), key,
            mime.toStdString(), static_cast<std::uint64_t>(bytes.size())};
        const auto read = [
                bytes
            ](
                addon::Invocation_context&,
                std::uint64_t offset,
                std::uint32_t maximum)
            {
                const std::string_view content(bytes.constData(), bytes.size());
                return std::optional<std::string>(content.substr(static_cast<std::size_t>(offset), maximum));
            };
        if (!channel->add_resource(reference, read)) {
            fail("native_resource_capacity");
            return {};
        }
        m_resources.emplace(key, reference);
        return reference;
    }

    std::optional<addon::Session_chat_resource> local_resource(const QString& path)
    {
        const auto found = m_files.constFind(path);
        if (found != m_files.cend()) return found.value();
        QFile file(path);
        QByteArray bytes;
        if (read_media_file(file, bytes)) {
            return {};
        }
        const auto mime = QMimeDatabase{}.mimeTypeForFileNameAndData(path, bytes).name();
        const auto reference = resource(bytes, mime);
        if (reference) m_files.insert(path, *reference);
        return reference;
    }

    void data(Record& record, const QJsonObject& value)
    {
        const auto bytes = QJsonDocument(value).toJson(QJsonDocument::Compact);
        if (bytes.size() > static_cast<qsizetype>(addon::k_max_session_chat_data_bytes)) {
            record.data_resource = resource(bytes, "application/json");
        }
        else record.data = contract_object(value);
    }

    Record block(const QJsonObject& native, const QString& turn, const QString& suffix, Kind kind, const QString& state)
    {
        Record record;
        const auto item_id = native.value("id").toString();
        record.id = identifier("block:", item_id.toUtf8() + '\0' + suffix.toUtf8());
        record.message_id = item_id.toStdString();
        record.turn_id = turn.toStdString();
        record.role = native.value("type") == "userMessage" ? "user" : "assistant";
        record.kind = kind;
        record.state = state == "streaming" ? State::IN_PROGRESS : State::COMPLETED;
        if (state == "failed") record.state = State::FAILED;
        if (state == "cancelled") record.state = State::CANCELLED;
        if (native.value("status") == "failed" || (native.contains("error") && !native.value("error").isNull())) record.state = State::FAILED;
        if (native.value("status") == "declined" || native.value("status") == "cancelled") record.state = State::CANCELLED;
        const auto phase = native.value("phase").toString();
        record.phase = phase == "final_answer" ? addon::Session_chat_phase::FINAL :
            phase == "commentary" ? addon::Session_chat_phase::COMMENTARY : addon::Session_chat_phase::UNKNOWN;
        return record;
    }

    void media(Record& record, const QJsonObject& content)
    {
        const auto type = content.value("type").toString();
        if (type == "localImage" || type == "localAudio" || content.contains("path")) {
            const auto path = content.value("path").toString();
            record.label    = bounded_label(QFileInfo(path).fileName());
            record.resource = local_resource(path);
        }
        else
        if (content.value("data").isString()) {
            const auto decoded = QByteArray::fromBase64Encoding(content.value("data").toString().toLatin1(),
                QByteArray::AbortOnBase64DecodingErrors);
            if (decoded && decoded.decoded.size() <= k_resource_bytes) {
                const auto mime = content.value("mimeType").toString("application/octet-stream");
                record.resource = resource(decoded.decoded, mime);
            }
        }
        else
        if (const auto media = chat_native_media(content.value("url").toString())) {
            const auto decoded = QByteArray::fromBase64Encoding(media->base64.toLatin1(),
                QByteArray::AbortOnBase64DecodingErrors);
            record.label = bounded_label(media->name);
            if (decoded && decoded.decoded.size() <= k_resource_bytes) {
                record.resource = resource(decoded.decoded, media->type);
            }
        }
        auto detail = media_detail(content);
        if (record.resource) detail.remove("url");
        if (!record.resource) detail.insert("unavailable_reason", "native_media_unavailable");
        data(record, detail);
    }

    std::vector<Record> project(const QJsonObject& envelope)
    {
        const auto native = envelope.value("item").toObject();
        const auto type = native.value("type").toString();
        const auto turn = envelope.value("turnId").toString();
        const auto state = envelope.value("state").toString();
        std::vector<Record> records;
        auto make = [&](const QString& suffix, Kind kind) { return block(native, turn, suffix, kind, state); };
        if (type == "agentMessage" || type == "plan") {
            auto record = make("text", Kind::MARKDOWN);
            record.text = native.value("text").toString().toStdString();
            auto detail = native;
            detail.remove("text");
            data(record, detail);
            records.push_back(std::move(record));
        }
        else
        if (type == "reasoning") {
            for (const auto* field : {"summary", "content"}) {
                int index = 0;
                for (const auto& text : native.value(field).toArray()) {
                    auto record = make(QString::fromLatin1(field) + QString::number(index++), Kind::REASONING);
                    record.text = text.toString().toStdString();
                    records.push_back(std::move(record));
                }
            }
        }
        else
        if (type == "userMessage") {
            int index = 0;
            for (const auto& value : native.value("content").toArray()) {
                const auto content = value.toObject();
                const auto kind = content.value("type").toString();
                auto record = make(QString::number(index++), kind == "text" ? Kind::MARKDOWN :
                    kind.contains("image", Qt::CaseInsensitive) ? Kind::IMAGE :
                    kind.contains("audio", Qt::CaseInsensitive) ? Kind::AUDIO : Kind::FILE);
                if (kind == "text") record.text = content.value("text").toString().toStdString();
                else media(record, content);
                records.push_back(std::move(record));
            }
        }
        else
        if (type == "turnError") {
            auto record = make("error", Kind::TEXT);
            record.role = "system";
            record.text = error_sentence(native.value("error").toObject()).toStdString();
            records.push_back(std::move(record));
        }
        else
        if (type == "imageView" || type == "imageGeneration") {
            auto record = make("image", Kind::IMAGE);
            auto content = native;
            if (type == "imageGeneration") {
                content.remove("result");
                if (native.value("savedPath").isString()) content.insert("path", native.value("savedPath"));
                else { content.insert("data", native.value("result")); content.insert("mimeType", "image/png"); }
            }
            media(record, content);
            records.push_back(std::move(record));
        }
        else {
            auto call = make("call", Kind::TOOL_CALL);
            call.tool_call_id = native.value("id").toString().toStdString();
            call.label = bounded_label(native.value("tool").toString(native.value("name").toString(type)));
            if (type == "commandExecution") call.text = native.value("command").toString().toStdString();
            auto detail = native;
            detail.remove("result"); detail.remove("aggregatedOutput"); detail.remove("contentItems"); detail.remove("output");
            data(call, detail);
            records.push_back(std::move(call));
            if (native.value("aggregatedOutput").isString()) {
                auto output = make("output", Kind::TOOL_RESULT);
                output.tool_call_id = native.value("id").toString().toStdString();
                output.text = native.value("aggregatedOutput").toString().toStdString();
                records.push_back(std::move(output));
            }
            const auto result = native.value("result").toObject();
            if (!result.isEmpty() || native.contains("output") || native.value("contentItems").isArray()) {
                auto output = make("result", Kind::TOOL_RESULT);
                output.tool_call_id = native.value("id").toString().toStdString();
                // The pictures and the sound of a result follow as blocks of their own.
                data(output, result.isEmpty() ? QJsonObject{{"output", native.value("output")},
                    {"content", native.value("contentItems")}} : tool_result_detail(result));
                records.push_back(std::move(output));
                int index = 0;
                for (const auto& value : result.value("content").toArray()) {
                    const auto part = value.toObject();
                    const auto kind = part.value("type").toString();
                    auto output_part = make("result:" + QString::number(index++), kind == "image" ? Kind::IMAGE :
                        kind == "audio" ? Kind::AUDIO : kind == "text" ? Kind::MARKDOWN : Kind::FILE);
                    output_part.tool_call_id = native.value("id").toString().toStdString();
                    if (kind == "text") output_part.text = part.value("text").toString().toStdString();
                    else media(output_part, part);
                    records.push_back(std::move(output_part));
                }
            }
        }
        return records;
    }

    void publish()
    {
        std::vector<Record> records;
        for (const auto& id : m_order) {
            const auto found = m_records.constFind(id);
            if (found == m_records.cend()) continue;
            records.insert(records.end(), found->begin(), found->end());
            const auto widget = m_widgets.constFind(id);
            if (widget != m_widgets.cend()) records.push_back(widget->record);
        }
        if (!channel->replace_records(std::move(records))) fail("native_projection_invalid");
    }

    void upsert(const QJsonObject& envelope)
    {
        const auto native = envelope.value("item").toObject();
        const auto id = native.value("id").toString();
        if (id.isEmpty()) { fail("native_item_invalid"); return; }
        if (native.value("type") == "turnError" && key_refused(native.value("error").toObject())) {
            // Nobody can sign in to a confined program or give it another key.
            m_input_refusal = addon::reason::k_sign_in_required;
            return;
        }
        auto projected = project(envelope);
        const auto previous = m_records.constFind(id);
        if (previous == m_records.cend()) m_order.push_back(id);
        else {
            for (auto& record : projected) {
                for (const auto& old : *previous) {
                    if (record.id != old.id) continue;
                    record.revision = old.revision;
                    if (record != old) ++record.revision;
                    break;
                }
            }
        }
        m_records.insert(id, std::move(projected));
        // Only a widget can need its native origin again. A media block already
        // has immutable bytes with the channel.
        if (envelope.value("state") == "complete" && native.value("type") == "mcpToolCall" &&
            native.value("result").isObject() && (native.contains("mcpAppUi") || native.contains("mcpAppResourceUri")))
        {
            m_widget_origins.insert(id, envelope);
            if (!m_widget_loading.contains(id)) {
                schedule_widget(id, native);
            }
        }
        else {
            m_widget_origins.remove(id);
        }
    }

    request_entry_t project_request(const QJsonObject& native, std::uint64_t revision)
    {
        request_entry_t entry;
        entry.native = native;
        auto& request = entry.projected;
        request.id = identifier("request:", chat_native_id(native.value("id")).toUtf8());
        request.revision = revision;
        const auto method = native.value("method").toString();
        const auto params = native.value("params").toObject();
        request.message_id = params.value("itemId").toString().toStdString();
        request.prompt = params.value("message").toString(params.value("reason").toString()).toStdString();
        QJsonObject detail;
        if (method == "item/commandExecution/requestApproval" || method == "item/fileChange/requestApproval" ||
            method == "item/permissions/requestApproval") {
            request.kind = addon::Session_chat_request_kind::APPROVAL;
            const bool permissions = method == "item/permissions/requestApproval";
            request.title = permissions ? "Approve permissions" : method.contains("commandExecution") ? "Approve command" : "Approve file changes";
            const auto decisions = approval_decisions(method, params);
            QJsonArray options;
            int index = 0;
            for (const auto& decision : decisions) {
                const auto name = permissions ? QString(index == 0 ? "Allow for this turn" : index == 1 ? "Allow for this session" : "Decline") :
                    decision.isString() ? decision.toString() : decision.toObject().keys().value(0);
                options.push_back(QJsonObject{{"id", QString::number(index++)}, {"label", name}, {"value", decision}});
            }
            detail = {{"decisions", options}, {"detail", params}};
            request.response_available = true;
        }
        else
        if (method == "item/tool/requestUserInput") {
            request.kind = addon::Session_chat_request_kind::CHOICE;
            request.title = "Answer Codex";
            QJsonArray questions;
            for (const auto& value : params.value("questions").toArray()) {
                const auto native_question = value.toObject();
                QJsonArray options;
                for (const auto& choice : native_question.value("options").toArray()) {
                    const auto option = choice.toObject();
                    options.push_back(QJsonObject{{"label", option.value("label")},
                        {"value", option.value("label")}, {"description", option.value("description")}});
                }
                questions.push_back(QJsonObject{{"id", native_question.value("id")},
                    {"label", native_question.value("header")}, {"prompt", native_question.value("question")},
                    {"multiple", false}, {"options", options}, {"allow_other", native_question.value("isOther")},
                    {"secret", native_question.value("isSecret")}});
            }
            detail.insert("questions", questions);
            request.response_available = true;
        }
        else
        if (method == "mcpServer/elicitation/request") {
            request.title = bounded_label(params.value("serverName").toString());
            const auto mode = params.value("mode").toString();
            if (mode == "url") {
                request.kind = addon::Session_chat_request_kind::URL;
                detail.insert("url", params.value("url"));
                request.response_available = true;
            }
            else
            if (mode == "form" || mode == "openai/form" || mode == "openaiForm") {
                request.kind = addon::Session_chat_request_kind::FORM;
                detail.insert("schema", params.value("requestedSchema"));
                request.response_available = params.value("requestedSchema").isObject();
                if (params.value("requestedSchema").toObject().value("type") != "object") detail.insert("response_wrapper", "value");
            }
            else detail.insert("native", params);
        }
        else {
            request.title = "Native Codex request";
            detail.insert("native", params);
        }
        if (!request.response_available) request.response_reason = "native_response_unsupported";
        const auto bytes = QJsonDocument(detail).toJson(QJsonDocument::Compact);
        if (bytes.size() > static_cast<qsizetype>(addon::k_max_session_chat_data_bytes)) request.data_resource = resource(bytes, "application/json");
        else request.data = contract_object(detail);
        return entry;
    }

    void publish_requests()
    {
        std::vector<addon::Session_chat_pending_request> requests;
        for (const auto& entry : m_requests) requests.push_back(entry.projected);
        if (!channel->replace_requests(std::move(requests))) fail("native_requests_invalid");
    }

    void publish_input()
    {
        channel->set_input_available(m_input_refusal.empty(), m_input_refusal);
    }

    void set_working(const QJsonObject& value)
    {
        if (reports_activity) channel->set_working(value.value("working").toBool());
    }

    void reset(const QJsonObject& snapshot)
    {
        ++m_generation;
        channel->reset();
        m_records.clear(); m_widget_origins.clear(); m_order.clear(); m_requests.clear();
        m_resources.clear(); m_files.clear(); m_widgets.clear(); m_widget_loading.clear();
        const auto thread = snapshot.value("thread").toObject();
        m_title = thread.value("name").toString(thread.value("preview").toString());
        m_available = true;
        m_input_refusal.clear();
        channel->set_features(native_features());
        set_working(snapshot);
        for (const auto& item : std::exchange(m_history_items, {})) {
            upsert(item);
        }
        for (const auto& value : std::exchange(m_history_requests, {})) {
            auto entry = project_request(value, ++m_request_revision);
            const auto key = QString::fromStdString(entry.projected.id);
            m_requests.insert(key, std::move(entry));
        }
        publish();
        publish_requests();
        // An observer can wake in between. It learns that it can send and that it
        // has everything only when that is so. The snapshot is all that the view
        // gets of what was before.
        publish_input();
        channel->set_history_state(true, snapshot.value("wholeHistory").toBool() ?
            addon::Session_chat_history_coverage::COMPLETE : addon::Session_chat_history_coverage::RETAINED_WINDOW);
    }

    void event(const QJsonObject& message)
    {
        std::lock_guard guard(m_mutex);
        if (channel->closed()) return;
        const auto method = message.value("method").toString();
        const auto params = message.value("params").toObject();
        if (params.contains("streamId") && params.value("streamId").toString().toStdString() != channel->stream_id()) return;
        const auto value = params.value("value").toObject();
        if (method == "unavailable") {
            if (value.value("reason") != addon::reason::k_tool_confinement_violated) {
                fail("native_stream_unavailable");
                return;
            }
            // The conversation stays readable until its program is gone, so that
            // the host can learn the reason.
            m_available     = false;
            m_input_refusal = addon::reason::k_tool_confinement_violated;
            publish_input();
            std::fprintf(stderr, "Codex was ended because it used another tool than those of the host: %s\n",
                qUtf8Printable(value.value("tool").toString()));
            return;
        }
        // The relay sends the entire snapshot on this socket before the
        // reset, including on open. A disconnect discards it as a unit.
        if (method == "historyItem") {
            m_history_items.push_back(value);
            return;
        }
        if (method == "historyRequest") {
            m_history_requests.push_back(value);
            return;
        }
        if (method == "reset") {
            if (value.value("thread").toObject().value("id").toString().toStdString() != conversation_id) {
                fail("native_stream_unavailable");
                return;
            }
            reset(value);
            return;
        }
        if (!m_available) return;
        if (method == "item") { upsert(value); publish(); publish_input(); }
        else
        if (method == "turn") set_working(value);
        else
        if (method == "catalogChanged") {
            ++m_generation;
            m_widgets.clear();
            m_widget_loading.clear();
            publish();
            if (value.value("status") == "ready") {
                for (auto item = m_widget_origins.cbegin(); item != m_widget_origins.cend(); ++item) {
                    schedule_widget(item.key(), item->value("item").toObject());
                }
            }
        }
        else
        if (method == "request") {
            const auto key = QString::fromStdString(identifier("request:", chat_native_id(value.value("id")).toUtf8()));
            const auto old = m_requests.constFind(key);
            const auto revision = old != m_requests.cend() && old->native == value ? old->projected.revision : ++m_request_revision;
            m_requests.insert(key, project_request(value, revision));
            publish_requests();
        }
        else
        if (method == "resolved") {
            m_requests.remove(QString::fromStdString(identifier("request:", chat_native_id(value.value("requestId")).toUtf8())));
            publish_requests();
        }
    }

    chat_native_reply_t rpc(addon::Invocation_context& context, const QString& method, QJsonObject params)
    {
        return connection->call(context, "rpc", {{"streamId", QString::fromStdString(channel->stream_id())},
            {"method", method}, {"params", params}});
    }

    void rpc_async(const QString& method, QJsonObject params, Chat_connection::Reply_handler callback)
    {
        connection->call_async("rpc", {{"streamId", QString::fromStdString(channel->stream_id())},
            {"method", method}, {"params", params}}, std::move(callback));
    }

    Mutation submit(addon::Invocation_context& context, const addon::Session_chat_submit_request& request)
    {
        QJsonArray input;
        for (const auto& part : request.inputs) {
            if (part.kind == addon::Session_chat_input_kind::TEXT) {
                input.push_back(QJsonObject{{"type", "text"}, {"text", QString::fromStdString(part.text)}, {"text_elements", QJsonArray{}}});
            }
            else
            if (part.kind == addon::Session_chat_input_kind::IMAGE || part.kind == addon::Session_chat_input_kind::AUDIO) {
                // Codex would keep the path. The host may delete the file after the answer.
                QFile file(QString::fromStdString(part.path));
                QByteArray bytes;
                if (const auto* reason = read_media_file(file, bytes)) {
                    return rejected(reason);
                }
                input.push_back(QJsonObject{
                    {"type", part.kind == addon::Session_chat_input_kind::IMAGE ? "image" : "audio"},
                    {"url", chat_native_media_url({QString::fromStdString(part.mime_type), QFileInfo(file).fileName(),
                        QString::fromLatin1(bytes.toBase64())})}});
            }
            else return rejected("native_file_input_unsupported");
        }
        {
            std::lock_guard guard(m_mutex);
            if (!m_available) return unavailable();
        }
        // The SDK handles replays within one view. Codex needs a distinct
        // message ID and note name across all the views of this thread.
        const auto client = QString::fromStdString(addon::random_nonce_hex());
        QJsonObject parameters{{"input", input}, {"clientUserMessageId", client}};
        if (!request.note.empty()) {
            // Codex leaves out a text it had already under the same name.
            parameters.insert("additionalContext", QJsonObject{
                {"host_note_" + client, QJsonObject{
                    {"value", QString::fromStdString(request.note)}, {"kind", "application"}}}});
        }
        // Codex gives the input to a running turn or starts one. Only it knows
        // whether the turn seen here still takes input.
        const auto reply = rpc(context, "turn/start", parameters);
        const auto receipt = reply.result ? reply.result->value("turn").toObject().value("id").toString() : QString{};
        if (reply.result && receipt.isEmpty()) return {Disposition::UNCERTAIN, "native_reply_invalid", {}, addon::Json_value::object(), {}};
        return outcome(reply, receipt.toStdString());
    }

    Mutation respond(addon::Invocation_context& context, const addon::Session_chat_respond_request& request)
    {
        request_entry_t entry;
        {
            std::lock_guard guard(m_mutex);
            const auto pending = m_requests.constFind(QString::fromStdString(request.request_id));
            if (!m_available || pending == m_requests.cend() || pending->projected.revision != request.revision ||
                !pending->projected.response_available) return unavailable("native_request_unavailable");
            entry = *pending;
        }
        const auto method = entry.native.value("method").toString();
        const auto parameters = entry.native.value("params").toObject();
        const auto answer = native_object(request.response);
        const bool cancel = request.kind == addon::Session_chat_response_kind::CANCEL;
        QJsonObject response;
        if (entry.projected.kind == addon::Session_chat_request_kind::APPROVAL) {
            const bool permissions = method == "item/permissions/requestApproval";
            const auto allowed = approval_decisions(method, parameters);
            const auto decision = cancel ? (permissions ? allowed.last() : QJsonValue("cancel")) : answer.value("decision");
            if (!allowed.contains(decision)) return rejected("native_decision_invalid");
            if (permissions) response = decision.toObject();
            else response.insert("decision", decision);
        }
        else
        if (method == "item/tool/requestUserInput") {
            QJsonObject answers;
            const auto supplied = answer.value("answers").toObject();
            if (!cancel) {
                for (const auto& value : parameters.value("questions").toArray()) {
                    const auto question = value.toObject();
                    const auto id = question.value("id").toString();
                    const auto choice = supplied.value(id);
                    if (!choice.isString()) return rejected("native_answer_invalid");
                    bool allowed = question.value("isOther").toBool() || question.value("options").toArray().isEmpty();
                    for (const auto& option : question.value("options").toArray()) allowed = allowed || option.toObject().value("label") == choice;
                    if (!allowed) return rejected("native_answer_invalid");
                    answers.insert(id, QJsonObject{{"answers", QJsonArray{choice}}});
                }
                if (answers.size() != supplied.size()) return rejected("native_answer_invalid");
            }
            response.insert("answers", answers);
        }
        else
        if (method == "mcpServer/elicitation/request") {
            QJsonValue content = answer;
            if (parameters.value("mode") == "url") content = QJsonValue::Null;
            else
            if (parameters.value("requestedSchema").toObject().value("type") != "object") content = answer.value("value");
            response = {{"action", cancel ? "cancel" : "accept"}, {"content", cancel ? QJsonValue::Null : content}, {"_meta", QJsonValue::Null}};
        }
        else return unavailable("native_response_unsupported");
        const auto reply = connection->call(context, "respond", {{"streamId", QString::fromStdString(channel->stream_id())},
            {"requestId", entry.native.value("id")}, {"result", response}});
        // Stock JSON-RPC responses have no winning-answer acknowledgement.
        // serverRequest/resolved also follows native withdrawal, so this route
        // cannot promote a private relay result into confirmed acceptance.
        if (reply.result)
            return {Disposition::UNCERTAIN, "native_reply_invalid", {}, addon::Json_value::object(), {}};
        return outcome(reply, {});
    }

    Mutation interrupt(addon::Invocation_context& context, const addon::Session_chat_interrupt_request& request)
    {
        const auto reply = connection->call(context, "interrupt",
            {{"streamId", QString::fromStdString(channel->stream_id())}});
        return reply.rejected && reply.reason == k_chat_native_idle ? unavailable(k_chat_native_idle)
            : outcome(reply, request.operation_id);
    }

    QJsonObject catalog_parameters(const QJsonObject& origin) const
    {
        QJsonObject parameters{{"serverName", origin.value("server")}, {"detail", "toolsAndAuthOnly"}, {"limit", 100}};
        if (origin.value("environmentId").isString()) parameters.insert("environmentId", origin.value("environmentId"));
        return parameters;
    }

    QJsonObject permitted_tools(const QJsonObject& origin, const QJsonObject& response) const
    {
        QJsonObject permitted;
        const auto server = origin.value("server").toString();
        const auto environment = origin.value("environmentId").toString();
        const auto app = origin.value("appContext").toObject();
        for (const auto& value : response.value("data").toArray()) {
            const auto entry = value.toObject();
            if (entry.value("name") != server || entry.value("environmentId").toString() != environment ||
                (entry.contains("toolsError") && !entry.value("toolsError").isNull())) continue;
            const auto tools = entry.value("tools").toObject();
            for (auto it = tools.begin(); it != tools.end(); ++it) {
                const auto descriptor = it.value().toObject();
                const auto metadata = descriptor.value("_meta").toObject();
                const auto ui = metadata.value("ui").toObject();
                const auto visibility = ui.value("visibility").toArray();
                const bool standard_app = !ui.isEmpty() && (visibility.isEmpty() || visibility.contains("app"));
                if (!standard_app && !metadata.value("openai/widgetAccessible").toBool()) continue;
                if (server == "codex_apps") {
                    const auto connector = metadata.value("connector_id").toString(metadata.value("connectorId").toString());
                    const auto original_connector = app.value("connectorId").toString();
                    const auto original_link = app.value("linkId").toString();
                    if (original_connector.isEmpty() || !app.contains("linkId") || connector != original_connector) continue;
                    const bool explicit_link = metadata.value("_codex_apps").toObject().value("requires_explicit_link_id").toBool();
                    if (explicit_link && original_link.trimmed().isEmpty()) continue;
                    if (!explicit_link && metadata.value("link_id").toString() != original_link) continue;
                }
                const auto name = descriptor.value("name").toString();
                if (!name.isEmpty()) permitted.insert(name, descriptor);
            }
        }
        return permitted;
    }

    void publish_widget_data(widget_entry_t& widget)
    {
        auto detail = widget.data;
        const auto bytes = QJsonDocument(detail).toJson(QJsonDocument::Compact);
        if (bytes.size() > static_cast<qsizetype>(addon::k_max_session_chat_data_bytes)) {
            widget.record.data_resource = resource(bytes, "application/json");
            detail.remove("tool_input"); detail.remove("tool_result"); detail.remove("metadata");
            if (QJsonDocument(detail).toJson(QJsonDocument::Compact).size() > static_cast<qsizetype>(addon::k_max_session_chat_data_bytes)) detail = {};
        }
        else widget.record.data_resource.reset();
        widget.record.widget->data = contract_object(detail);
    }

    void schedule_widget(const QString& id, const QJsonObject& origin)
    {
        const auto uri = origin.value("mcpAppUi").toObject().value("resourceUri").toString(
            origin.value("mcpAppResourceUri").toString());
        if (uri.isEmpty()) return;
        m_widget_loading.insert(id);
        const auto generation = m_generation;
        const auto weak = weak_from_this();
        QJsonObject parameters{{"server", origin.value("server")}, {"uri", uri}};
        if (origin.value("server") == "codex_apps") parameters.insert("originCallId", id);
        else
        if (origin.value("environmentId").isString()) parameters.insert("environmentId", origin.value("environmentId"));
        rpc_async("mcpServer/resource/read", parameters, [weak, id, uri, origin, generation](chat_native_reply_t reply) {
            const auto stream = weak.lock();
            if (!stream || !reply.result) return;
            {
                std::lock_guard guard(stream->m_mutex);
                if (!stream->m_available || stream->m_generation != generation ||
                    !stream->m_widget_origins.contains(id))
                {
                    return;
                }
                if (origin.value("server") == "codex_apps" && reply.result->value("originCallId") != id) return;
                for (const auto& value : reply.result->value("contents").toArray()) {
                    const auto content = value.toObject();
                    const auto mime = content.value("mimeType").toString();
                    if (!mime.startsWith("text/html") || content.value("uri") != uri) continue;
                    QByteArray html;
                    if (content.value("text").isString()) html = content.value("text").toString().toUtf8();
                    else
                    if (content.value("blob").isString()) {
                        const auto decoded = QByteArray::fromBase64Encoding(content.value("blob").toString().toLatin1(),
                            QByteArray::AbortOnBase64DecodingErrors);
                        if (!decoded) continue;
                        html = decoded.decoded;
                    }
                    else continue;
                    const auto reference = stream->resource(html, mime);
                    if (!reference) return;
                    const auto envelope = stream->m_widget_origins.value(id);
                    auto record = stream->block(origin, envelope.value("turnId").toString(), "widget", Kind::WIDGET, "complete");
                    record.tool_call_id = id.toStdString();
                    const auto metadata = content.value("_meta").toObject();
                    const auto ui = metadata.value("ui").toObject();
                    QJsonObject detail{{"tool_input", origin.value("arguments")}, {"tool_result", origin.value("result")},
                        {"metadata", metadata}, {"csp", ui.value("csp")}, {"permissions", ui.value("permissions")},
                        {"action_names", QJsonArray{}}, {"capabilities", QJsonObject{}},
                        {"native_family", origin.value("server") == "codex_apps" ? "codex_apps" : "mcp"}};
                    addon::Session_chat_widget widget{addon::random_nonce_hex(), id.toStdString(), *reference, addon::Json_value::object()};
                    record.widget = std::move(widget);
                    widget_entry_t entry{std::move(record), origin, {}, detail};
                    stream->publish_widget_data(entry);
                    stream->m_widgets.insert(id, std::move(entry));
                    stream->publish();
                    break;
                }
            }
            stream->rpc_async("mcpServerStatus/list", stream->catalog_parameters(origin),
                [weak, id, origin, generation](chat_native_reply_t catalog) {
                    const auto current = weak.lock();
                    if (!current || !catalog.result) return;
                    std::lock_guard guard(current->m_mutex);
                    auto widget = current->m_widgets.find(id);
                    if (!current->m_available || current->m_generation != generation || widget == current->m_widgets.end()) return;
                    widget->tools = current->permitted_tools(origin, *catalog.result);
                    QJsonArray names;
                    for (const auto& name : widget->tools.keys()) names.push_back(name);
                    widget->data.insert("action_names", names);
                    widget->data.insert("capabilities", QJsonObject{{"tools", QJsonObject{{"call", !names.isEmpty()}}}});
                    current->publish_widget_data(*widget);
                    ++widget->record.revision;
                    current->publish();
                });
        });
    }

    Mutation app_action(addon::Invocation_context& context, const addon::Session_chat_app_action_request& request)
    {
        widget_entry_t widget;
        std::uint64_t generation;
        {
            std::lock_guard guard(m_mutex);
            const auto current = m_widgets.constFind(QString::fromStdString(request.tool_call_id));
            if (!m_available || current == m_widgets.cend() || current->record.id != request.record_id ||
                current->record.message_id != request.message_id || !current->record.widget ||
                current->record.widget->id != request.widget_id || !current->tools.contains(QString::fromStdString(request.name)))
            {
                return unavailable("native_widget_unavailable");
            }
            widget = *current;
            generation = m_generation;
        }
        // The current native catalog and original account are rechecked. The
        // app supplies a tool name and arguments, never server/account/metadata.
        const auto catalog = rpc(context, "mcpServerStatus/list", catalog_parameters(widget.origin));
        if (!catalog.result) return unavailable("native_widget_catalog_unavailable");
        const auto tools = permitted_tools(widget.origin, *catalog.result);
        const auto name = QString::fromStdString(request.name);
        if (!tools.contains(name)) return unavailable("native_widget_action_unavailable");
        auto arguments = native_object(request.arguments);
        if (widget.origin.value("server") == "codex_apps") {
            const auto link = widget.origin.value("appContext").toObject().value("linkId").toString();
            if (arguments.contains("link_id") && arguments.value("link_id") != link) return rejected("native_widget_account_mismatch");
            if (tools.value(name).toObject().value("_meta").toObject().value("_codex_apps").toObject().value("requires_explicit_link_id").toBool()) {
                arguments.insert("link_id", link);
            }
        }
        {
            std::lock_guard guard(m_mutex);
            const auto current = m_widgets.constFind(QString::fromStdString(request.tool_call_id));
            if (!m_available || m_generation != generation || current == m_widgets.cend() ||
                current->record.widget->id != request.widget_id) return unavailable("native_widget_unavailable");
        }
        QJsonObject parameters{{"server", widget.origin.value("server")}, {"tool", name}, {"arguments", arguments}};
        if (widget.origin.value("environmentId").isString()) parameters.insert("environmentId", widget.origin.value("environmentId"));
        const auto reply = rpc(context, "mcpServer/tool/call", parameters);
        if (reply.result && !reply.result->value("content").isArray())
            return {Disposition::UNCERTAIN, "native_reply_invalid", {}, addon::Json_value::object(), {}};
        auto result = outcome(reply, request.operation_id);
        if (reply.result) {
            std::lock_guard guard(m_mutex);
            if (m_available && m_generation == generation) {
                const auto bytes = QJsonDocument(*reply.result).toJson(QJsonDocument::Compact);
                if (bytes.size() > static_cast<qsizetype>(addon::k_max_session_chat_data_bytes)) result.data_resource = resource(bytes, "application/json");
                else result.data = contract_object(*reply.result);
            }
        }
        return result;
    }

    std::mutex m_mutex;
    bool m_available = false;
    std::string m_input_refusal;   // why the conversation takes no message; empty while it does
    std::uint64_t m_generation = 0;
    std::uint64_t m_request_revision = 0;
    QString m_title;
    QList<QJsonObject> m_history_items;
    QList<QJsonObject> m_history_requests;
    QList<QString> m_order;
    QMap<QString, QJsonObject> m_widget_origins;
    QMap<QString, std::vector<Record>> m_records;
    QMap<QString, request_entry_t> m_requests;
    std::map<std::string, addon::Session_chat_resource> m_resources;
    QMap<QString, addon::Session_chat_resource> m_files;
    QMap<QString, widget_entry_t> m_widgets;
    QSet<QString> m_widget_loading;
};

} // namespace

struct Chat_provider::Impl
{
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Chat_stream>> streams;
    std::set<std::string> retired;

    std::shared_ptr<Chat_stream> find(const std::string& id)
    {
        std::lock_guard guard(mutex);
        const auto found = streams.find(id);
        return found == streams.end() ? nullptr : found->second;
    }

    void close(const std::string& id)
    {
        std::shared_ptr<Chat_stream> stream;
        {
            std::lock_guard guard(mutex);
            const auto found = streams.find(id);
            if (found == streams.end()) return;
            stream = std::move(found->second);
            streams.erase(found);
            retired.insert(id);
        }
        stream->close();
    }
};

Chat_provider::Chat_provider() : m_impl(std::make_unique<Impl>()) {}

Chat_provider::~Chat_provider()
{
    for (const auto& [id, stream] : m_impl->streams) stream->close();
}

void Chat_provider::handle(addon::Invocation_context& context)
{
    addon::Contract_failure failure;
    const auto& invocation = context.request();
    const auto failed = [&] { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); };
    if (invocation.operation == addon::k_session_chat_list_operation) {
        const auto request = addon::decode_session_chat_list_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        Chat_connection connection(request->target.binding, {});
        addon::Session_chat_list_result result;
        result.reason = "native_runtime_unavailable";
        if (connection.ready(context)) {
            const auto reply = connection.call(context, "list", {});
            if (reply.rejected) result.reason = reply.reason;
            if (reply.result) {
                result.available = true;
                result.reason.clear();
                for (const auto& value : reply.result->value("conversations").toArray()) {
                    const auto candidate = value.toObject();
                    const auto id = candidate.value("id").toString().toStdString();
                    if (id <= request->cursor) continue;
                    if (result.candidates.size() == request->limit) { result.more = true; break; }
                    result.candidates.push_back({id, bounded_label(candidate.value("label").toString())});
                    result.cursor = id;
                }
            }
        }
        context.succeed(addon::encode_session_chat_list_result(result));
        return;
    }
    if (invocation.operation == addon::k_session_chat_open_operation) {
        const auto request = addon::decode_session_chat_open_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto key = addon::serialize_json_canonical(addon::encode_session_chat_target(request->target));
        std::shared_ptr<Chat_stream> stream;
        {
            std::lock_guard guard(m_impl->mutex);
            const auto existing = m_impl->streams.find(request->subscription_id);
            if (existing != m_impl->streams.end()) {
                stream = existing->second;
                if (stream->target_key != key || stream->conversation_id != request->conversation_id || !stream->opened || stream->channel->closed()) {
                    context.fail(addon::Result_status::UNAVAILABLE, "session_chat_open_conflict");
                    return;
                }
                context.succeed(addon::encode_session_chat_open_result(stream->result()));
                return;
            }
            if (m_impl->streams.size() >= 128 || m_impl->retired.size() + m_impl->streams.size() >= 4096 ||
                m_impl->retired.contains(request->subscription_id))
            {
                context.fail(addon::Result_status::UNAVAILABLE, "session_chat_stream_unavailable");
                return;
            }
            stream = std::make_shared<Chat_stream>();
            stream->target = request->target;
            stream->target_key = key;
            stream->conversation_id = request->conversation_id;
            stream->reports_activity = request->activity;
            stream->start(request->subscription_id);
            m_impl->streams.emplace(request->subscription_id, stream);
        }
        bool retained = false;
        const auto cleanup = qScopeGuard([&] { if (!retained || context.cancel_requested()) m_impl->close(request->subscription_id); });
        if (stream->connection->ready(context)) {
            const auto reply = stream->connection->call(context, "open", {{"streamId", QString::fromStdString(request->subscription_id)},
                {"threadId", QString::fromStdString(request->conversation_id)}});
            retained = reply.result && stream->initialize() && !context.cancel_requested();
        }
        if (retained) context.succeed(addon::encode_session_chat_open_result(stream->result()));
        else {
            addon::Session_chat_open_result result;
            result.reason = "native_conversation_unavailable";
            context.succeed(addon::encode_session_chat_open_result(result));
        }
        return;
    }
    if (invocation.operation == addon::k_session_chat_close_operation) {
        const auto request = addon::decode_session_chat_close_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        m_impl->close(request->stream_id);
        context.succeed(addon::Json_value::object());
        return;
    }
    if (invocation.operation == addon::k_session_chat_observe_operation) {
        const auto request = addon::decode_session_chat_observe_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        if (!stream || !stream->opened) { context.fail(addon::Result_status::UNAVAILABLE, "session_chat_closed"); return; }
        const auto result = stream->channel->observe(context, *request, &failure);
        if (result) context.succeed(addon::encode_session_chat_batch(*result));
        else failed();
        return;
    }
    if (invocation.operation == addon::k_session_chat_submit_operation) {
        const auto request = addon::decode_session_chat_submit_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        context.succeed(addon::encode_session_chat_mutation_result(stream && stream->opened ?
            stream->channel->submit(context, *request) : unavailable("session_chat_closed")));
        return;
    }
    if (invocation.operation == addon::k_session_chat_respond_operation) {
        const auto request = addon::decode_session_chat_respond_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        context.succeed(addon::encode_session_chat_mutation_result(stream && stream->opened ?
            stream->channel->respond(context, *request) : unavailable("session_chat_closed")));
        return;
    }
    if (invocation.operation == addon::k_session_chat_app_action_operation) {
        const auto request = addon::decode_session_chat_app_action_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        context.succeed(addon::encode_session_chat_mutation_result(stream && stream->opened ?
            stream->channel->app_action(context, *request) : unavailable("session_chat_closed")));
        return;
    }
    if (invocation.operation == addon::k_session_chat_interrupt_operation) {
        const auto request = addon::decode_session_chat_interrupt_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        context.succeed(addon::encode_session_chat_mutation_result(stream && stream->opened ?
            stream->channel->interrupt(context, *request) : unavailable("session_chat_closed")));
        return;
    }
    if (invocation.operation == addon::k_session_chat_read_resource_operation) {
        const auto request = addon::decode_session_chat_read_resource_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto stream = m_impl->find(request->stream_id);
        addon::Session_chat_read_resource_result result;
        result.reason = "session_chat_closed";
        if (stream && stream->opened) result = stream->channel->read_resource(context, *request);
        context.succeed(addon::encode_session_chat_read_resource_result(result));
        return;
    }
    context.reject_unknown_operation();
}

} // namespace codex
