#include "codex_chat.h"

#include "codex_conversation.h"
#include "codex_conversation_source.h"
#include "codex_session_wake.h"

#include <logonomic_cli_addon/json_utilities.h>
#include <logonomic_cli_addon/package_source.h>
#include <logonomic_cli_addon/session_chat_channel.h>
#include <logonomic_cli_addon/session_chat_jsonl.h>

#include <QScopeGuard>

#include <atomic>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
namespace fs = std::filesystem;

struct Stream
{
    addon::Session_chat_target target;
    Conversation_store_source native_source;
    std::unique_ptr<Conversation_projection> projection;
    std::shared_ptr<addon::Session_chat_channel> channel;
    std::unique_ptr<addon::Session_chat_jsonl_source> source;
    std::mutex source_mutex;
    std::atomic_bool opened = false;
    std::string target_key;

    void close()
    {
        channel->close();
        std::lock_guard guard(source_mutex);
        if (source) source->close();
    }

    bool publish(bool reset, addon::Contract_failure* failure)
    {
        std::vector<addon::Session_chat_record> records;
        const auto& messages = projection->messages();
        const auto& ids = projection->message_ids();
        for (std::size_t index = 0; index < messages.size(); ++index) {
            auto blocks = addon::session_chat_records(ids[index], messages[index]);
            records.insert(records.end(), std::make_move_iterator(blocks.begin()), std::make_move_iterator(blocks.end()));
        }
        channel->set_input_available(chat_input_available(target), "native_queue_unavailable");
        return channel->replace_records(std::move(records), reset, failure);
    }

    bool read(bool initial, const std::function<bool()>& cancelled, addon::Contract_failure* failure)
    {
        bool reset = false;
        const auto consume = [&](const addon::Json_value& row, addon::Contract_failure* error) {
            return projection->append(row, error);
        };
        const auto reset_projection = [&] { reset = true; projection->reset(); };
        const auto acquired = initial
            ? std::optional<bool>(source->open(cancelled, consume, reset_projection, failure))
            : source->read_pending(cancelled, consume, reset_projection, failure);
        if (!acquired || (initial && !*acquired)) return false;
        if (!*acquired) return true;
        // SQLite metadata can select a replacement rollout. Its exact DB/WAL
        // interest wakes this check; an idle observe does not open the store.
        const auto selected = conversation_store_source(
            addon::path_from_utf8(addon::json::text(target.binding, "codex_home")),
            addon::path_from_utf8(addon::json::text(target.binding, "sqlite_home")),
            target.provider_session_id, cancelled, failure);
        if (!selected || selected->path != native_source.path || selected->history_mode != native_source.history_mode) {
            if (failure) *failure = {"session_chat_resync_required", {}};
            return false;
        }
        if (!projection->identity_seen()) {
            if (failure) *failure = {"conversation_source_invalid", {}};
            return false;
        }
        return publish(reset, failure);
    }
};

} // namespace

struct Chat_provider::Impl
{
    std::shared_ptr<vnm::filesystem_observation::Service> service;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Stream>> streams;
    std::set<std::string> retired;

    std::shared_ptr<Stream> find(const std::string& id)
    {
        std::lock_guard guard(mutex);
        const auto item = streams.find(id);
        return item == streams.end() ? nullptr : item->second;
    }

    void close(const std::string& id)
    {
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard guard(mutex);
            const auto item = streams.find(id);
            if (item != streams.end()) {
                stream = std::move(item->second);
                streams.erase(item);
                retired.insert(id);
            }
        }
        if (stream) stream->close();
    }
};

Chat_provider::Chat_provider(std::shared_ptr<vnm::filesystem_observation::Service> service)
    : m_impl(std::make_unique<Impl>())
{
    m_impl->service = std::move(service);
}

Chat_provider::~Chat_provider()
{
    for (const auto& [id, stream] : m_impl->streams) stream->close();
}

void Chat_provider::handle(addon::Invocation_context& context)
{
    addon::Contract_failure failure;
    const auto& invocation = context.request();
    const auto failed = [&] { context.fail(addon::Result_status::FAILED, failure.reason_code, failure.detail); };
    if (invocation.operation == addon::k_session_chat_open_operation) {
        const auto request = addon::decode_session_chat_open_request(invocation.payload, &failure);
        if (!request) { failed(); return; }
        const auto key = addon::serialize_json_canonical(addon::encode_session_chat_target(request->target));
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard guard(m_impl->mutex);
            const auto existing = m_impl->streams.find(request->subscription_id);
            if (existing != m_impl->streams.end()) {
                const auto& current = existing->second;
                if (current->target_key != key || !current->opened || current->channel->closed()) {
                    context.fail(addon::Result_status::UNAVAILABLE, "session_chat_open_conflict");
                    return;
                }
                const bool input = chat_input_available(current->target);
                context.succeed(addon::encode_session_chat_open_result(
                    {true, {}, request->subscription_id, input, input ? "" : "native_queue_unavailable"}));
                return;
            }
            if (m_impl->retired.contains(request->subscription_id) ||
                m_impl->retired.size() + m_impl->streams.size() >= 4096 || m_impl->streams.size() >= 128)
            {
                context.fail(addon::Result_status::UNAVAILABLE, "session_chat_stream_unavailable");
                return;
            }
            stream = std::make_shared<Stream>();
            stream->target = request->target;
            stream->target_key = key;
            stream->channel = std::make_shared<addon::Session_chat_channel>(request->subscription_id,
                [target = request->target](auto& call, const auto& input) { return submit_chat_input(target, input, call); });
            // Reserve the caller-selected identity before native acquisition.
            // close can revoke it even while initial capture is in flight.
            m_impl->streams.emplace(request->subscription_id, stream);
        }
        bool retained = false;
        const auto cleanup = qScopeGuard([&] {
            if (!retained || context.cancel_requested()) m_impl->close(request->subscription_id);
        });
        const auto cancelled = [&] { return context.cancel_requested() || stream->channel->closed(); };
        const auto selected = conversation_store_source(
            addon::path_from_utf8(addon::json::text(request->target.binding, "codex_home")),
            addon::path_from_utf8(addon::json::text(request->target.binding, "sqlite_home")),
            request->target.provider_session_id, cancelled, &failure);
        bool ready = false;
        if (selected && !cancelled()) {
            stream->native_source = *selected;
            stream->projection = std::make_unique<Conversation_projection>(
                request->target.provider_session_id, selected->history_mode);
            const auto database = addon::path_from_utf8(addon::json::text(request->target.binding, "sqlite_home")) /
                "state_5.sqlite";
            std::weak_ptr<addon::Session_chat_channel> weak_channel = stream->channel;
            {
                std::lock_guard guard(stream->source_mutex);
                if (!cancelled()) stream->source = std::make_unique<addon::Session_chat_jsonl_source>(m_impl->service, selected->path,
                    [weak_channel] { if (const auto channel = weak_channel.lock()) channel->notify_source_changed(); },
                    std::vector<fs::path>{database, addon::path_from_utf8(addon::path_to_utf8(database) + "-wal")});
            }
            if (stream->source) ready = stream->read(true, cancelled, &failure);
        }
        if (!ready || cancelled()) {
            m_impl->close(request->subscription_id);
            context.succeed(addon::encode_session_chat_open_result({false,
                failure.reason_code.empty() ? "session_chat_closed" : failure.reason_code, {}, false, {}}));
            return;
        }
        std::weak_ptr<Stream> weak = stream;
        stream->channel->set_refresh_handler([weak] {
            const auto current = weak.lock();
            if (!current || current->channel->closed()) return;
            addon::Contract_failure failure;
            if (!current->read(false, [&] { return current->channel->closed(); }, &failure))
                current->channel->invalidate(failure.reason_code);
        });
        stream->opened = true;
        const bool input = chat_input_available(stream->target);
        context.succeed(addon::encode_session_chat_open_result(
            {true, {}, request->subscription_id, input, input ? "" : "native_queue_unavailable"}));
        retained = true;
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
        const auto result = stream && stream->opened ? stream->channel->submit(context, *request)
            : addon::Session_chat_submit_result{addon::Session_chat_disposition::UNAVAILABLE, "session_chat_closed", std::nullopt};
        context.succeed(addon::encode_session_chat_submit_result(result));
        return;
    }
    context.reject_unknown_operation();
}

} // namespace codex
