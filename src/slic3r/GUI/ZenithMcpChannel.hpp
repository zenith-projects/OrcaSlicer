#ifndef slic3r_GUI_ZenithMcpChannel_hpp_
#define slic3r_GUI_ZenithMcpChannel_hpp_

// Authenticated localhost transport for the Zenith config channel.
// Kept free of wx and libslic3r so it can be tested on its own.
//
// Loopback alone does not keep callers out: any local process can connect, and
// a web page can POST to 127.0.0.1. Each JSON line must therefore carry the
// token written to a file only the current user can read. Anything else,
// including an HTTP request line, closes the connection before the request
// reaches the UI thread.

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <sys/stat.h>
#  include <sys/time.h>
#  include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>

namespace Slic3r { namespace GUI { namespace ZenithMcp {

#ifdef _WIN32
using Socket = SOCKET;
static constexpr Socket BAD_SOCKET = INVALID_SOCKET;
inline void close_socket(Socket s) { ::closesocket(s); }
#else
using Socket = int;
static constexpr Socket BAD_SOCKET = -1;
inline void close_socket(Socket s) { ::close(s); }
#endif

// Presets carry whole G-code blocks, so a line can be large, but not unbounded.
constexpr std::size_t MAX_LINE_BYTES = 8 * 1024 * 1024;
// Clients are served one at a time. An idle one must not block the others.
constexpr int IDLE_TIMEOUT_MS = 10000;

// Receives an authenticated request, without its token, and returns the response.
using Handler = std::function<std::string(const std::string&)>;

// mcp/zenith_orca_mcp.py resolves the same path. Keep both in sync.
inline std::filesystem::path token_path()
{
#ifdef _WIN32
    const wchar_t* base = ::_wgetenv(L"APPDATA");
    if (!base || !*base) return {};
    return std::filesystem::path(base) / L"OrcaSlicer" / L"zenith_mcp_token";
#else
    const char* base = std::getenv("HOME");
    if (!base || !*base) return {};
    return std::filesystem::path(base) / ".zenith_orca_mcp_token";
#endif
}

inline std::string make_token()
{
    static const char digits[] = "0123456789abcdef";
    std::random_device random;
    std::string token;
    for (int word = 0; word < 8; ++word) {
        const std::uint32_t bits = random();
        for (int shift = 0; shift < 32; shift += 4)
            token.push_back(digits[(bits >> shift) & 0xF]);
    }
    return token;
}

inline bool write_token(const std::filesystem::path& path, const std::string& token)
{
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // Recreate the file so it never keeps permissions from an older one.
    std::filesystem::remove(path, ec);
#ifdef _WIN32
    // %APPDATA% is already restricted to the current user.
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << token;
    file.close();
    return !file.fail();
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
    if (fd < 0) return false;
    const bool written = ::write(fd, token.data(), token.size()) == static_cast<ssize_t>(token.size());
    return ::close(fd) == 0 && written;
#endif
}

inline bool same_token(const std::string& a, const std::string& b)
{
    if (a.empty() || a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

// Checks the token and returns the request without it.
inline bool authorize(const std::string& line, const std::string& token, std::string& request)
{
    nlohmann::json body = nlohmann::json::parse(line, nullptr, false);
    if (body.is_discarded() || !body.is_object()) return false;
    const auto sent = body.find("token");
    if (sent == body.end() || !sent->is_string() || !same_token(sent->get<std::string>(), token))
        return false;
    body.erase("token");
    request = body.dump();
    return true;
}

inline bool send_all(Socket client, const std::string& data)
{
    std::size_t sent = 0;
    while (sent < data.size()) {
#ifdef _WIN32
        const int count = ::send(client, data.data() + sent, static_cast<int>(data.size() - sent), 0);
#else
        const auto count = ::send(client, data.data() + sent, data.size() - sent, 0);
#endif
        if (count <= 0) return false;
        sent += static_cast<std::size_t>(count);
    }
    return true;
}

inline void serve(Socket client, const std::string& token, const Handler& handler)
{
#ifdef _WIN32
    const DWORD timeout = IDLE_TIMEOUT_MS;
#else
    timeval timeout{};
    timeout.tv_sec = IDLE_TIMEOUT_MS / 1000;
#endif
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));

    std::string buffer;
    char chunk[4096];
    bool open = true;
    while (open) {
        const auto got = ::recv(client, chunk, sizeof(chunk), 0);
        if (got <= 0) break;
        std::size_t scan = buffer.size();
        buffer.append(chunk, chunk + got);
        for (std::size_t nl = buffer.find('\n', scan); open && nl != std::string::npos; nl = buffer.find('\n')) {
            std::string line = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            std::string request;
            if (!authorize(line, token, request)) {
                send_all(client, "{\"error\":\"unauthorized\",\"ok\":false}\n");
                open = false;
                break;
            }
            open = send_all(client, handler(request) + "\n");
        }
        if (buffer.size() > MAX_LINE_BYTES) break;
    }
    close_socket(client);
}

// Blocks for the life of the process. Returns only if the channel cannot start.
inline void listen_loop(int port, const std::filesystem::path& token_file, const Handler& handler)
{
#ifdef _WIN32
    WSADATA data{};
    if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
#endif
    const Socket server = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server == BAD_SOCKET) return;
    int yes = 1;
#ifdef _WIN32
    // On Windows SO_REUSEADDR would let another process take over this port.
    ::setsockopt(server, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof(yes));
#else
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // The token is written only by the instance that owns the port, so a second
    // window does not invalidate the first one. Without a token, do not listen.
    std::string token;
    bool ready = ::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    if (ready) {
        try {
            token = make_token();
            ready = write_token(token_file, token);
        } catch (const std::exception&) {
            ready = false;
        }
    }
    if (!ready || ::listen(server, 4) != 0) {
        close_socket(server);
        return;
    }
    for (;;) {
        const Socket client = ::accept(server, nullptr, nullptr);
        if (client == BAD_SOCKET) continue;
        serve(client, token, handler);
    }
}

}}} // namespace Slic3r::GUI::ZenithMcp

#endif
