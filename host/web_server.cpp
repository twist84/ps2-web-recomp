#include "web_server.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cctype>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "Ws2_32.lib")
using t_socket = SOCKET;
constexpr t_socket k_invalid_socket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using t_socket = int;
constexpr t_socket k_invalid_socket = -1;
#endif

namespace ps2ctl
{
namespace
{

constexpr std::size_t k_max_header = 64u << 10;
constexpr std::size_t k_max_body = 64u << 20;
constexpr std::size_t k_max_message = 64u << 10;
constexpr std::size_t k_chunk = 1u << 20;
constexpr auto k_room_idle = std::chrono::hours(1);
constexpr std::string_view k_room_letters = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

struct s_http_request
{
    std::string m_method;
    std::string m_target;
    std::map<std::string, std::string> m_headers;
    std::string m_body;
};

struct s_room
{
    std::map<std::string, std::vector<std::string>> m_inboxes;
    std::chrono::steady_clock::time_point m_seen;
};

struct s_server_state
{
    std::filesystem::path m_build;
    std::filesystem::path m_disc;
    std::filesystem::path m_game;
    std::filesystem::path m_record;
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::map<std::string, s_room> m_rooms;
};

std::string lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
    {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string mime_type(const std::filesystem::path& path)
{
    const std::string extension = lower_ascii(path.extension().string());
    if (extension == ".html") return "text/html; charset=utf-8";
    if (extension == ".js" || extension == ".mjs") return "text/javascript; charset=utf-8";
    if (extension == ".wasm") return "application/wasm";
    if (extension == ".css") return "text/css; charset=utf-8";
    if (extension == ".json") return "application/json; charset=utf-8";
    if (extension == ".png") return "image/png";
    if (extension == ".webp") return "image/webp";
    return "application/octet-stream";
}

bool send_all(t_socket socket, const char* data, std::size_t size)
{
    std::size_t sent = 0;
    while (sent < size)
    {
#ifdef _WIN32
        const int amount = ::send(socket, data + sent, static_cast<int>(std::min<std::size_t>(size - sent, INT_MAX)), 0);
#else
#ifdef MSG_NOSIGNAL
        const ssize_t amount = ::send(socket, data + sent, size - sent, MSG_NOSIGNAL);
#else
        const ssize_t amount = ::send(socket, data + sent, size - sent, 0);
#endif
#endif
        if (amount <= 0) return false;
        sent += static_cast<std::size_t>(amount);
    }
    return true;
}

bool send_all(t_socket socket, std::string_view data)
{
    return send_all(socket, data.data(), data.size());
}

void send_response(t_socket socket, int status, std::string_view reason,
                   std::string_view content_type, std::string_view body,
                   const std::vector<std::pair<std::string, std::string>>& extra = {},
                   bool head = false, std::optional<std::size_t> length_override = std::nullopt)
{
    std::ostringstream header;
    header << "HTTP/1.1 " << status << ' ' << reason << "\r\n"
           << "Content-Type: " << content_type << "\r\n"
           << "Content-Length: " << length_override.value_or(body.size()) << "\r\n"
           << "Cache-Control: no-cache\r\n"
           << "Cross-Origin-Opener-Policy: same-origin\r\n"
           << "Cross-Origin-Embedder-Policy: require-corp\r\n"
           << "Cross-Origin-Resource-Policy: same-origin\r\n"
           << "Connection: close\r\n";
    for (const auto& [name, value] : extra) header << name << ": " << value << "\r\n";
    header << "\r\n";
    const std::string text = header.str();
    if (!send_all(socket, text)) return;
    if (!head && !body.empty()) send_all(socket, body);
}

void send_error(t_socket socket, int status, std::string_view reason, std::string_view detail)
{
    send_response(socket, status, reason, "text/plain; charset=utf-8", detail);
}

void send_json_error(t_socket socket, int status, std::string_view reason, std::string_view detail)
{
    send_response(socket, status, reason, "application/json", "{\"error\":\"" + std::string(detail) + "\"}");
}

// Checks the grammar of a JSON text. Room messages are relayed as they came, so
// a broken one would break the whole reply that carries it.
class c_json_check
{
public:
    explicit c_json_check(std::string_view text) : m_text(text) {}

    bool object()
    {
        space();
        if (m_at >= m_text.size() || m_text[m_at] != '{' || !value(0)) return false;
        space();
        return m_at == m_text.size();
    }

private:
    void space()
    {
        while (m_at < m_text.size() && std::string_view(" \t\r\n").find(m_text[m_at]) != std::string_view::npos) ++m_at;
    }

    bool take(char c)
    {
        space();
        if (m_at >= m_text.size() || m_text[m_at] != c) return false;
        ++m_at;
        return true;
    }

    bool word(std::string_view expected)
    {
        if (!m_text.substr(m_at).starts_with(expected)) return false;
        m_at += expected.size();
        return true;
    }

    bool digits()
    {
        const std::size_t begin = m_at;
        while (m_at < m_text.size() && m_text[m_at] >= '0' && m_text[m_at] <= '9') ++m_at;
        return m_at != begin;
    }

    bool number()
    {
        if (m_text[m_at] == '-') ++m_at;
        if (m_at < m_text.size() && m_text[m_at] == '0') ++m_at;
        else if (!digits()) return false;
        if (m_at < m_text.size() && m_text[m_at] == '.')
        {
            ++m_at;
            if (!digits()) return false;
        }
        if (m_at < m_text.size() && (m_text[m_at] == 'e' || m_text[m_at] == 'E'))
        {
            ++m_at;
            if (m_at < m_text.size() && (m_text[m_at] == '+' || m_text[m_at] == '-')) ++m_at;
            if (!digits()) return false;
        }
        return true;
    }

    bool string()
    {
        if (!take('"')) return false;
        while (m_at < m_text.size())
        {
            const char c = m_text[m_at++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') continue;
            if (m_at >= m_text.size()) return false;
            const char escape = m_text[m_at++];
            if (escape == 'u')
            {
                for (int i = 0; i < 4; ++i, ++m_at)
                    if (m_at >= m_text.size() || !std::isxdigit(static_cast<unsigned char>(m_text[m_at]))) return false;
            }
            else if (std::string_view("\"\\/bfnrt").find(escape) == std::string_view::npos) return false;
        }
        return false;
    }

    bool value(int depth)
    {
        space();
        if (depth > 32 || m_at >= m_text.size()) return false;
        const char c = m_text[m_at];
        if (c == '"') return string();
        if (c == 't') return word("true");
        if (c == 'f') return word("false");
        if (c == 'n') return word("null");
        if (c != '{' && c != '[') return number();
        const char close = c == '{' ? '}' : ']';
        ++m_at;
        if (take(close)) return true;
        do
        {
            if (c == '{' && (!string() || !take(':'))) return false;
            if (!value(depth + 1)) return false;
        }
        while (take(','));
        return take(close);
    }

    std::string_view m_text;
    std::size_t m_at = 0;
};

bool receive_request(t_socket socket, s_http_request& request)
{
    std::string data;
    std::array<char, 8192> buffer{};
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos)
    {
#ifdef _WIN32
        const int amount = ::recv(socket, buffer.data(), static_cast<int>(buffer.size()), 0);
#else
        const ssize_t amount = ::recv(socket, buffer.data(), buffer.size(), 0);
#endif
        if (amount <= 0) return false;
        data.append(buffer.data(), static_cast<std::size_t>(amount));
        if (data.size() > k_max_header) return false;
        header_end = data.find("\r\n\r\n");
    }
    std::istringstream lines(data.substr(0, header_end));
    if (!(lines >> request.m_method >> request.m_target)) return false;
    std::string line;
    std::getline(lines, line);
    while (std::getline(lines, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = lower_ascii(line.substr(0, colon));
        std::string value = line.substr(colon + 1);
        const auto first = value.find_first_not_of(" \t");
        if (first == std::string::npos) value.clear();
        else value.erase(0, first);
        request.m_headers[std::move(key)] = std::move(value);
    }
    std::size_t content_length = 0;
    if (const auto it = request.m_headers.find("content-length"); it != request.m_headers.end())
    {
        const auto [ptr, error] = std::from_chars(it->second.data(), it->second.data() + it->second.size(), content_length);
        if (error != std::errc{} || ptr != it->second.data() + it->second.size() || content_length > k_max_body)
            return false;
    }
    request.m_body = data.substr(header_end + 4);
    while (request.m_body.size() < content_length)
    {
#ifdef _WIN32
        const int amount = ::recv(socket, buffer.data(), static_cast<int>(std::min<std::size_t>(buffer.size(), content_length - request.m_body.size())), 0);
#else
        const ssize_t amount = ::recv(socket, buffer.data(), std::min<std::size_t>(buffer.size(), content_length - request.m_body.size()), 0);
#endif
        if (amount <= 0) return false;
        request.m_body.append(buffer.data(), static_cast<std::size_t>(amount));
    }
    if (request.m_body.size() > content_length) request.m_body.resize(content_length);
    return true;
}

std::string decode_path(std::string_view value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        if (value[i] == '%' && i + 2 < value.size())
        {
            unsigned int byte = 0;
            const auto [ptr, error] = std::from_chars(value.data() + i + 1, value.data() + i + 3, byte, 16);
            if (error == std::errc{} && ptr == value.data() + i + 3)
            {
                decoded.push_back(static_cast<char>(byte));
                i += 2;
                continue;
            }
        }
        decoded.push_back(value[i]);
    }
    return decoded;
}

bool valid_token(std::string_view token, bool room)
{
    if (room) return token.size() == 6 && std::all_of(token.begin(), token.end(), [](char c)
        { return k_room_letters.find(c) != std::string_view::npos; });
    return !token.empty() && token.size() <= 16 && std::all_of(token.begin(), token.end(), [](unsigned char c)
        { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); });
}

bool handle_room(s_server_state& state, t_socket socket, const s_http_request& request,
                 const std::string& path)
{
    if (!path.starts_with("/room")) return false;
    if (request.m_method == "POST" && request.m_body.size() > k_max_message)
    {
        send_json_error(socket, 413, "Content Too Large", "message too large");
        return true;
    }
    if (request.m_method == "POST" && path == "/room")
    {
        static std::mutex random_mutex;
        static std::mt19937 random(std::random_device{}());
        std::string code(6, 'A');
        {
            std::lock_guard random_lock(random_mutex);
            std::lock_guard lock(state.m_mutex);
            const auto now = std::chrono::steady_clock::now();
            std::erase_if(state.m_rooms, [&](const auto& room) { return now - room.second.m_seen > k_room_idle; });
            do
            {
                for (char& c : code) c = k_room_letters[random() % k_room_letters.size()];
            }
            while (state.m_rooms.contains(code));
            state.m_rooms.emplace(code, s_room{{}, std::chrono::steady_clock::now()});
        }
        send_response(socket, 200, "OK", "application/json", "{\"room\":\"" + code + "\"}");
        return true;
    }
    std::vector<std::string> parts;
    std::size_t begin = 6;
    while (begin < path.size())
    {
        const std::size_t end = path.find('/', begin);
        parts.push_back(path.substr(begin, end == std::string::npos ? end : end - begin));
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    if (parts.size() != 2 || !valid_token(parts[0], true) || !valid_token(parts[1], false))
    {
        send_json_error(socket, 404, "Not Found", "no such room");
        return true;
    }
    const std::string code = parts[0];
    const std::string user = parts[1];
    if (request.m_method == "POST")
    {
        if (!c_json_check(request.m_body).object())
        {
            send_json_error(socket, 400, "Bad Request", "bad message");
            return true;
        }
        std::lock_guard lock(state.m_mutex);
        const auto room = state.m_rooms.find(code);
        if (room == state.m_rooms.end())
        {
            send_json_error(socket, 404, "Not Found", "no such room");
            return true;
        }
        room->second.m_inboxes[user].push_back(request.m_body);
        room->second.m_seen = std::chrono::steady_clock::now();
        state.m_changed.notify_all();
        send_response(socket, 200, "OK", "application/json", "{}");
        return true;
    }
    if (request.m_method != "GET")
    {
        send_error(socket, 405, "Method Not Allowed", "method not allowed");
        return true;
    }
    std::uint64_t after = 0;
    const auto query = request.m_target.find("after=");
    if (query != std::string::npos)
    {
        const char* first = request.m_target.data() + query + 6;
        const char* last = request.m_target.data() + request.m_target.size();
        const auto [ptr, error] = std::from_chars(first, last, after);
        if (error != std::errc{} || ptr == first) after = 0;
    }
    std::vector<std::string> messages;
    std::uint64_t next = after;
    {
        std::unique_lock lock(state.m_mutex);
        const auto has_messages = [&]
        {
            const auto room = state.m_rooms.find(code);
            if (room == state.m_rooms.end()) return true;
            const auto inbox = room->second.m_inboxes.find(user);
            return inbox != room->second.m_inboxes.end() && inbox->second.size() > after;
        };
        state.m_changed.wait_for(lock, std::chrono::seconds(20), has_messages);
        const auto room = state.m_rooms.find(code);
        if (room == state.m_rooms.end())
        {
            send_json_error(socket, 404, "Not Found", "no such room");
            return true;
        }
        room->second.m_seen = std::chrono::steady_clock::now();
        const auto inbox = room->second.m_inboxes.find(user);
        if (inbox != room->second.m_inboxes.end())
        {
            const std::size_t start = std::min<std::size_t>(static_cast<std::size_t>(after), inbox->second.size());
            for (std::size_t i = start; i < inbox->second.size(); ++i) messages.push_back(inbox->second[i]);
            next = start + messages.size();
        }
    }
    std::ostringstream body;
    body << "{\"messages\":[";
    for (std::size_t i = 0; i < messages.size(); ++i)
    {
        if (i) body << ',';
        body << messages[i];
    }
    body << "],\"next\":" << next << '}';
    send_response(socket, 200, "OK", "application/json", body.str());
    return true;
}

void handle_request(s_server_state& state, t_socket socket, s_http_request request)
{
    const std::size_t query_at = request.m_target.find('?');
    std::string path = decode_path(request.m_target.substr(0, query_at));
    if (handle_room(state, socket, request, path)) return;
    if (request.m_method == "PUT")
    {
        const std::string entry_prefix = "/entry/";
        const std::string vu_prefix = "/vu1/";
        if (path.starts_with(entry_prefix))
        {
            const std::string token = path.substr(entry_prefix.size());
            const auto colon = token.find(':');
            const std::string_view owner = colon == std::string::npos ? std::string_view{} : std::string_view(token).substr(0, colon);
            const std::string_view address = colon == std::string::npos ? std::string_view(token) : std::string_view(token).substr(colon + 1);
            const bool valid_owner = colon == std::string::npos || (!owner.empty() && owner.size() <= 64 &&
                std::all_of(owner.begin(), owner.end(), [](unsigned char c)
                    { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'; }));
            if (!valid_owner || address.empty() || address.size() > 8 ||
                !std::all_of(address.begin(), address.end(), [](unsigned char c)
                    { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
            {
                send_error(socket, 400, "Bad Request", "invalid entry point");
                return;
            }
            if (state.m_game.empty())
            {
                send_error(socket, 501, "Not Implemented", "entry recording is disabled");
                return;
            }
            const std::filesystem::path entries = state.m_game / "entries.txt";
            static std::mutex entries_mutex;
            std::lock_guard lock(entries_mutex);
            std::ifstream input(entries);
            for (std::string known; input >> known;)
            {
                if (known == token)
                {
                    send_response(socket, 200, "OK", "text/plain", "");
                    return;
                }
            }
            std::ofstream output(entries, std::ios::app);
            output << token << '\n';
            if (output) std::cout << "recorded entry point " << token << '\n' << std::flush;
            send_response(socket, output ? 201 : 500, output ? "Created" : "Internal Server Error", "text/plain", "");
            return;
        }
        if (path.starts_with(vu_prefix))
        {
            const std::string filename = path.substr(vu_prefix.size());
            // Upper case only, as the runtime names them: one program, one file.
            const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'); };
            if (filename.size() != 25 || filename.substr(16, 1) != "_" || filename.substr(21) != ".bin" || request.m_body.size() != 16384 ||
                !std::all_of(filename.begin(), filename.begin() + 16, hex) ||
                !std::all_of(filename.begin() + 17, filename.begin() + 21, hex))
            {
                send_error(socket, 400, "Bad Request", "invalid VU1 program");
                return;
            }
            if (state.m_record.empty())
            {
                send_error(socket, 501, "Not Implemented", "VU1 recording is disabled");
                return;
            }
            const std::filesystem::path directory = state.m_record;
            // Rewriting a known program would make the next launch rebuild for nothing.
            if (std::filesystem::exists(directory / filename))
            {
                send_response(socket, 200, "OK", "text/plain", "");
                return;
            }
            std::filesystem::create_directories(directory);
            std::ofstream output(directory / filename, std::ios::binary | std::ios::trunc);
            output.write(request.m_body.data(), static_cast<std::streamsize>(request.m_body.size()));
            output.flush();
            if (output) std::cout << "recorded " << filename << '\n' << std::flush;
            send_response(socket, output ? 201 : 500, output ? "Created" : "Internal Server Error", "text/plain", "");
            return;
        }
        send_error(socket, 404, "Not Found", "not found");
        return;
    }
    if (request.m_method != "GET" && request.m_method != "HEAD")
    {
        send_error(socket, 405, "Method Not Allowed", "method not allowed");
        return;
    }
    if (path == "/" || path == "/index.html") path = "/ps2web.html";
    else if (path.ends_with('/')) path += "index.html";
    std::filesystem::path target;
    if (path == "/disc.iso") target = state.m_disc;
    else
    {
        const std::filesystem::path relative = std::filesystem::path(path).relative_path().lexically_normal();
        if (relative.empty() || relative.string().starts_with(".."))
        {
            send_error(socket, 404, "Not Found", "not found");
            return;
        }
        target = (state.m_build / relative).lexically_normal();
    }
    std::error_code ec;
    const auto canonical_root = std::filesystem::weakly_canonical(state.m_build, ec);
    const auto canonical_target = std::filesystem::weakly_canonical(target, ec);
    const auto relative_target = canonical_target.lexically_relative(canonical_root);
    if (target != state.m_disc && (relative_target.empty() || *relative_target.begin() == ".."))
    {
        send_error(socket, 404, "Not Found", "not found");
        return;
    }
    if (!std::filesystem::is_regular_file(target, ec))
    {
        send_error(socket, 404, "Not Found", "not found");
        return;
    }
    std::vector<std::pair<std::string, std::string>> extra{{"Accept-Ranges", "bytes"}};
    const std::string type = mime_type(target);
    const bool ranged = request.m_headers.contains("range");
    const auto encodings = request.m_headers.find("accept-encoding");
    if (request.m_method == "GET" && !ranged && encodings != request.m_headers.end() && encodings->second.find("gzip") != std::string::npos)
    {
        // The build leaves compressed copies of its large files beside them.
        auto packed = target;
        packed += ".gz";
        std::error_code missing;
        const auto packed_time = std::filesystem::last_write_time(packed, missing);
        if (!missing && packed_time >= std::filesystem::last_write_time(target, missing) && !missing)
        {
            target = packed;
            extra.emplace_back("Content-Encoding", "gzip");
            extra.emplace_back("Vary", "Accept-Encoding");
        }
    }
    const std::uint64_t size = std::filesystem::file_size(target, ec);
    if (ec)
    {
        send_error(socket, 500, "Internal Server Error", "cannot inspect file");
        return;
    }
    std::uint64_t start = 0, end = size ? size - 1 : 0;
    int status = 200;
    std::string reason = "OK";
    if (const auto range = request.m_headers.find("range"); range != request.m_headers.end())
    {
        const std::string_view value(range->second);
        if (!value.starts_with("bytes="))
        {
            send_error(socket, 416, "Range Not Satisfiable", "invalid range");
            return;
        }
        const auto dash = value.find('-', 6);
        if (dash == std::string_view::npos)
        {
            send_error(socket, 416, "Range Not Satisfiable", "invalid range");
            return;
        }
        const auto [start_ptr, start_error] = std::from_chars(value.data() + 6, value.data() + dash, start);
        if (start_error != std::errc{} || start_ptr != value.data() + dash || start >= size)
        {
            send_error(socket, 416, "Range Not Satisfiable", "invalid range");
            return;
        }
        if (dash + 1 < value.size())
        {
            const auto [end_ptr, end_error] = std::from_chars(value.data() + dash + 1, value.data() + value.size(), end);
            if (end_error != std::errc{} || end_ptr != value.data() + value.size() || end < start)
            {
                send_error(socket, 416, "Range Not Satisfiable", "invalid range");
                return;
            }
        }
        end = std::min(end, size - 1);
        status = 206;
        reason = "Partial Content";
        extra.emplace_back("Content-Range", "bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(size));
    }
    // A disc image is several gigabytes, so files go out in pieces.
    std::ifstream input(target, std::ios::binary);
    input.seekg(static_cast<std::streamoff>(start));
    if (!input)
    {
        send_error(socket, 500, "Internal Server Error", "cannot read file");
        return;
    }
    std::uint64_t left = size ? end - start + 1 : 0;
    send_response(socket, status, reason, type, {}, extra, true, static_cast<std::size_t>(left));
    if (request.m_method == "HEAD") return;
    std::vector<char> chunk(static_cast<std::size_t>(std::min<std::uint64_t>(left, k_chunk)));
    while (left)
    {
        const std::size_t amount = static_cast<std::size_t>(std::min<std::uint64_t>(left, chunk.size()));
        if (!input.read(chunk.data(), static_cast<std::streamsize>(amount)) || !send_all(socket, chunk.data(), amount)) return;
        left -= amount;
    }
}

void close_socket(t_socket socket)
{
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

}

int run_web_server(const std::filesystem::path& build, const std::filesystem::path& disc,
                   const std::filesystem::path& game, const std::string& host,
                   std::uint16_t port, const std::filesystem::path& record,
                   const std::function<void()>& on_ready)
{
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
    {
        std::cerr << "Could not initialize Winsock.\n";
        return 1;
    }
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = host.empty() ? AI_PASSIVE : 0;
    addrinfo* addresses = nullptr;
    const std::string service = std::to_string(port);
    if (getaddrinfo(host.empty() ? nullptr : host.c_str(), service.c_str(), &hints, &addresses) != 0)
    {
        std::cerr << "Could not resolve web server address " << host << ".\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }
    int reuse = 1;
    t_socket server = k_invalid_socket;
    for (addrinfo* address = addresses; address; address = address->ai_next)
    {
        const t_socket candidate = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (candidate == k_invalid_socket) continue;
        setsockopt(candidate, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        if (bind(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0 &&
            listen(candidate, 16) == 0)
        {
            server = candidate;
            break;
        }
        close_socket(candidate);
    }
    freeaddrinfo(addresses);
    if (server == k_invalid_socket)
    {
        std::cerr << "Could not bind web server to " << host << ':' << port << ".\n";
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }
    s_server_state state;
    state.m_build = build;
    state.m_disc = disc;
    state.m_game = game;
    state.m_record = record.empty() ? (game.empty() ? std::filesystem::path{} : game / "vu1") : record;
    const bool wildcard = host.empty() || host == "0.0.0.0" || host == "::" || host == "[::]";
    const std::string display_host = wildcard ? "0.0.0.0" : host;
    const std::string printable_host = display_host.find(':') != std::string::npos &&
        !display_host.starts_with('[') ? '[' + display_host + ']' : display_host;
    std::cout << "Serving http://" << printable_host << ':' << port << "/ (Ctrl+C to stop)\n" << std::flush;
    if (on_ready) on_ready();
    for (;;)
    {
        const t_socket client = accept(server, nullptr, nullptr);
        if (client == k_invalid_socket) continue;
#ifdef SO_NOSIGPIPE
        int no_sigpipe = 1;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
        std::thread([&state, client]
        {
            // An exception leaving this thread would end the whole server.
            try
            {
                s_http_request request;
                if (receive_request(client, request)) handle_request(state, client, std::move(request));
            }
            catch (const std::exception& error)
            {
                std::cerr << "Request failed: " << error.what() << '\n';
            }
            close_socket(client);
        }).detach();
    }
    close_socket(server);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}

}
