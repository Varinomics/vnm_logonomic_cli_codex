#include "codex_app_server_probe.h"

#include <logonomic_cli_addon/ids.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <system_error>
#include <utility>

namespace codex {
namespace {

namespace addon = logonomic::cli_addon;
using Json      = addon::Json_value;
using Clock     = std::chrono::steady_clock;

Json object(std::initializer_list<addon::Json_member> members)
{
    return Json(Json::Object(members));
}

std::string request_line(std::int64_t id, const App_server_request& request)
{
    return addon::serialize_json(object({
        {"id", Json(id)}, {"method", Json(request.method)}, {"params", request.parameters}})) + '\n';
}

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket k_invalid_socket = INVALID_SOCKET;
void close_socket(Socket socket) { closesocket(socket); }
bool nonblocking(Socket socket) { u_long mode = 1; return ioctlsocket(socket, FIONBIO, &mode) == 0; }
#else
using Socket = int;
constexpr Socket k_invalid_socket = -1;
void close_socket(Socket socket) { close(socket); }
bool nonblocking(Socket socket) { return fcntl(socket, F_SETFL, O_NONBLOCK) == 0; }
#endif

struct Client
{
    Socket socket;
    std::string bytes;
    Clock::time_point started;
};

} // namespace

struct Loopback_receiver::Impl
{
    std::string path;
    Take_body take_body;
    Socket listener = k_invalid_socket;
    std::vector<Client> clients;
    std::string address;
    std::string token;
#ifdef _WIN32
    bool initialized = false;
#endif
};

Loopback_receiver::Loopback_receiver(std::string path, Take_body take_body)
:
    d(std::make_unique<Impl>())
{
    d->path      = std::move(path);
    d->take_body = std::move(take_body);
#ifdef _WIN32
    WSADATA data{};
    d->initialized = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (!d->initialized) return;
#endif
    d->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (d->listener == k_invalid_socket) return;
#ifdef _WIN32
    SetHandleInformation(reinterpret_cast<HANDLE>(d->listener), HANDLE_FLAG_INHERIT, 0);
#else
    fcntl(d->listener, F_SETFD, FD_CLOEXEC);
#endif
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = 0;
    if (bind(d->listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(d->listener, 8) != 0 || !nonblocking(d->listener)) return;
#ifdef _WIN32
    int size = sizeof(address);
#else
    socklen_t size = sizeof(address);
#endif
    if (getsockname(d->listener, reinterpret_cast<sockaddr*>(&address), &size) != 0) return;
    d->address = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    d->token   = addon::random_nonce_hex();
}

Loopback_receiver::~Loopback_receiver()
{
    for (const auto& client : d->clients) close_socket(client.socket);
    if (d->listener != k_invalid_socket) close_socket(d->listener);
#ifdef _WIN32
    if (d->initialized) WSACleanup();
#endif
}

bool Loopback_receiver::valid() const { return !d->address.empty(); }
const std::string& Loopback_receiver::address() const { return d->address; }
const std::string& Loopback_receiver::token() const { return d->token; }

void Loopback_receiver::poll()
{
    while (d->clients.size() < 8) {
        const Socket client = accept(d->listener, nullptr, nullptr);
        if (client == k_invalid_socket) break;
#ifdef _WIN32
        SetHandleInformation(reinterpret_cast<HANDLE>(client), HANDLE_FLAG_INHERIT, 0);
#else
        fcntl(client, F_SETFD, FD_CLOEXEC);
#ifdef __APPLE__
        const int no_sigpipe = 1;
        if (setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) != 0) {
            close_socket(client);
            continue;
        }
#endif
#endif
        if (!nonblocking(client)) { close_socket(client); continue; }
        d->clients.push_back({client, {}, Clock::now()});
    }
    for (auto iterator = d->clients.begin(); iterator != d->clients.end();) {
        bool close = false;
        std::array<char, 8192> buffer{};
        const auto count = recv(iterator->socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (count > 0) iterator->bytes.append(buffer.data(), static_cast<std::size_t>(count));
        if (count == 0 || iterator->bytes.size() > 1024 * 1024 + 16384 ||
            Clock::now() - iterator->started > std::chrono::seconds(3)) close = true;
        const auto boundary = iterator->bytes.find("\r\n\r\n");
        if (boundary == std::string::npos && iterator->bytes.size() > 16384) close = true;
        if (!close && boundary != std::string::npos) {
            std::string headers = iterator->bytes.substr(0, boundary);
            const bool correct_path = headers.starts_with("POST " + d->path + " HTTP/1.1\r\n");
            std::size_t content_length = 0;
            bool length_seen = false;
            bool authorization_seen = false;
            bool authorized = false;
            std::string content_type;
            bool malformed = !correct_path || boundary > 16384;
            std::size_t cursor = headers.find("\r\n") + 2;
            while (!malformed && cursor < headers.size()) {
                const auto end = headers.find("\r\n", cursor);
                const auto line = headers.substr(cursor, end - cursor);
                const auto colon = line.find(':');
                if (colon == std::string::npos || colon == 0) { malformed = true; break; }
                std::string name = line.substr(0, colon);
                std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : char(c); });
                const auto begin = line.find_first_not_of(" \t", colon + 1);
                const auto last = line.find_last_not_of(" \t");
                const auto value = begin == std::string::npos ? std::string{} : line.substr(begin, last - begin + 1);
                if (name == "authorization") {
                    malformed |= authorization_seen;
                    authorization_seen = true;
                    authorized = value == "Bearer " + d->token;
                }
                if (name == "content-type") content_type = value;
                if (name == "content-length") {
                    const auto converted = std::from_chars(value.data(), value.data() + value.size(), content_length);
                    malformed |= length_seen || converted.ec != std::errc{} || converted.ptr != value.data() + value.size() || content_length > 1024 * 1024;
                    length_seen = true;
                }
                if (name == "transfer-encoding") malformed = true;
                if (end == std::string::npos) break;
                cursor = end + 2;
            }
            if (malformed || !authorized || !length_seen || content_type != "application/json" ||
                iterator->bytes.size() > boundary + 4 + content_length)
            {
                close = true;
            }
            else
            if (iterator->bytes.size() == boundary + 4 + content_length) {
                d->take_body(std::string_view(iterator->bytes).substr(boundary + 4, content_length));
                constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
#if defined(_WIN32) || defined(__APPLE__)
                send(iterator->socket, response.data(), static_cast<int>(response.size()), 0);
#else
                send(iterator->socket, response.data(), response.size(), MSG_NOSIGNAL);
#endif
                close = true;
            }
        }
        if (close) { close_socket(iterator->socket); iterator = d->clients.erase(iterator); }
        else ++iterator;
    }
}

std::optional<Json> ask_app_server(
    const Verified_launch&          launch,
    const std::vector<std::string>& configuration,
    const addon::Environment&       environment,
    const std::string&              working_directory,
    App_server_request              request,
    Clock::time_point               deadline,
    addon::Invocation_context&      context,
    const Follow_up&                follow_up,
    const std::function<bool()>&    finished)
{
    std::vector<std::string> argv(launch.argv.begin(), launch.argv.begin() + launch.prefix_size);
    argv.insert(argv.end(), configuration.begin(), configuration.end());
    argv.push_back("app-server");
    addon::Probe_exchange exchange;
    exchange.initial_input = request_line(1, {"initialize", object({{"clientInfo",
        object({{"name", Json("logonomic-startup-probe")}, {"version", Json("1")}})},
        {"capabilities", object({{"experimentalApi", Json(true)}})}})});
    std::size_t         consumed = 0;
    std::int64_t        asked    = 1;
    std::optional<Json> response;
    exchange.on_output = [&](std::string_view bytes) -> std::optional<std::string> {
        std::string input;
        while (true) {
            const auto end = bytes.find('\n', consumed);
            if (end == std::string_view::npos) break;
            const auto message = addon::parse_json(bytes.substr(consumed, end - consumed), {}, nullptr);
            consumed = end + 1;
            const auto* id = message ? message->find("id") : nullptr;
            if (!message || !message->is_object()) return std::nullopt;
            if (!id || !id->is_integer()) continue;
            if (message->find("error")) return std::nullopt;
            const auto* result = message->find("result");
            if (!result || !result->is_object()) return std::nullopt;
            if (id->as_integer() != asked || response) continue;
            if (asked == 1) {
                if (result->as_object().empty()) return std::nullopt;
                input += "{\"method\":\"initialized\"}\n";
                input += request_line(++asked, request);
            }
            else
            if (const auto next = follow_up ? follow_up(*result) : std::nullopt) {
                input += request_line(++asked, *next);
            }
            else {
                response          = *result;
                exchange.complete = !finished;
            }
        }
        return input;
    };
    if (finished) {
        exchange.tick = [&] { exchange.complete = finished() && response; };
    }
    const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count());
    if (remaining <= 0 || !run_probe(argv, environment, working_directory, remaining, context, &exchange) || !exchange.complete) return std::nullopt;
    return response;
}

} // namespace codex
