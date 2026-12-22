#include "rs7000lcd/ws_server.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rs7000lcd {

// ---------------------------------------------------------------------------------------------- socket layer
// The few calls that differ between POSIX sockets and Winsock.  Sockets are kept as intptr_t, -1 = none (Winsock's
// INVALID_SOCKET is ~0, i.e. -1 as intptr_t).
namespace {
#if defined(_WIN32)
using ssize_t_ = int;
using len_t = int;                                     // Winsock lengths are int
constexpr int kNoSignal = 0;
bool winsock_up() {
    static const bool ok = [] { WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    return ok;
}
void sock_close(intptr_t fd) { ::closesocket(SOCKET(fd)); }
bool set_nonblock(intptr_t fd) { u_long on = 1; return ::ioctlsocket(SOCKET(fd), FIONBIO, &on) == 0; }
int sock_error() { return WSAGetLastError(); }
bool would_block(int e) { return e == WSAEWOULDBLOCK; }
bool interrupted(int e) { return e == WSAEINTR; }
std::string error_text(int e) {
    char b[256] = {0};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(e), 0, b, sizeof b, nullptr);
    std::string s(b);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
    return s + " (" + std::to_string(e) + ")";
}
#else
using ssize_t_ = ssize_t;
using len_t = size_t;
constexpr int kNoSignal = MSG_NOSIGNAL;
bool winsock_up() { return true; }
void sock_close(intptr_t fd) { ::close(int(fd)); }
bool set_nonblock(intptr_t fd) {
    const int fl = fcntl(int(fd), F_GETFL, 0);
    return fl >= 0 && fcntl(int(fd), F_SETFL, fl | O_NONBLOCK) == 0;
}
int sock_error() { return errno; }
bool would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
bool interrupted(int e) { return e == EINTR; }
std::string error_text(int e) { return std::strerror(e); }
#endif
intptr_t to_fd(decltype(::socket(0, 0, 0)) s) {
#if defined(_WIN32)
    return s == INVALID_SOCKET ? -1 : intptr_t(s);
#else
    return s;
#endif
}
int set_opt(intptr_t fd, int level, int name, int value) {
    return setsockopt(decltype(::socket(0, 0, 0))(fd), level, name, reinterpret_cast<const char*>(&value), sizeof value);
}
}  // namespace

// ---------------------------------------------------------------------------------------------- base64 / SHA-1
std::string base64_encode(const uint8_t* d, size_t n) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((n + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        const uint32_t v = (uint32_t(d[i]) << 16) | (uint32_t(d[i + 1]) << 8) | d[i + 2];
        o += T[v >> 18]; o += T[(v >> 12) & 63]; o += T[(v >> 6) & 63]; o += T[v & 63];
    }
    if (i + 1 == n) {
        const uint32_t v = uint32_t(d[i]) << 16;
        o += T[v >> 18]; o += T[(v >> 12) & 63]; o += "==";
    } else if (i + 2 == n) {
        const uint32_t v = (uint32_t(d[i]) << 16) | (uint32_t(d[i + 1]) << 8);
        o += T[v >> 18]; o += T[(v >> 12) & 63]; o += T[(v >> 6) & 63]; o += '=';
    }
    return o;
}

std::vector<uint8_t> sha1(const uint8_t* data, size_t n) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::vector<uint8_t> m(data, data + n);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    const uint64_t bits = uint64_t(n) * 8;
    for (int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (8 * i)));
    auto rol = [](uint32_t x, int s) { return (x << s) | (x >> (32 - s)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t(m[off + 4 * i]) << 24) | (uint32_t(m[off + 4 * i + 1]) << 16) | (uint32_t(m[off + 4 * i + 2]) << 8) | m[off + 4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::vector<uint8_t> out(20);
    for (int i = 0; i < 5; ++i) for (int j = 0; j < 4; ++j) out[4 * i + j] = uint8_t(h[i] >> (24 - 8 * j));
    return out;
}

std::string ws_accept_key(const std::string& key) {
    const std::string s = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    return base64_encode(sha1(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

// ---------------------------------------------------------------------------------------------- helpers
namespace {
std::string lower(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32); return s; }
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}
bool token_list_has(const std::string& list, const std::string& tok) {
    size_t i = 0;
    while (i <= list.size()) {
        size_t j = list.find(',', i);
        if (j == std::string::npos) j = list.size();
        if (lower(trim(list.substr(i, j - i))) == tok) return true;
        i = j + 1;
    }
    return false;
}
}  // namespace

bool WsServer::origin_allowed(const std::string& origin) {
    if (origin.empty() || origin == "null") return true;
    const size_t p = origin.find("://");
    if (p == std::string::npos) return false;
    std::string host = lower(origin.substr(p + 3));
    if (!host.empty() && host[0] == '[') {
        const size_t e = host.find(']');
        if (e == std::string::npos) return false;
        host = host.substr(0, e + 1);
    } else {
        const size_t c = host.find(':');
        if (c != std::string::npos) host.resize(c);
        const size_t s = host.find('/');
        if (s != std::string::npos) host.resize(s);
    }
    return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
}

std::string WsServer::frame(uint8_t opcode, const std::string& payload) {
    std::string f;
    f += char(0x80 | (opcode & 15));
    const size_t n = payload.size();
    if (n < 126) f += char(n);
    else if (n < 65536) { f += char(126); f += char(n >> 8); f += char(n & 255); }
    else { f += char(127); for (int i = 7; i >= 0; --i) f += char((uint64_t(n) >> (8 * i)) & 255); }
    f += payload;
    return f;
}

// ---------------------------------------------------------------------------------------------- lifecycle
WsServer::~WsServer() { close_all(); }

void WsServer::close_all() {
    for (auto& c : clients_) {
        if (c.fd >= 0) { sock_close(c.fd); c.fd = -1; if (c.ws && on_close) on_close(c.id); }
    }
    clients_.clear();
    if (fd_ >= 0) { sock_close(fd_); fd_ = -1; }
}

bool WsServer::listen(uint16_t port, std::string* err, const std::string& host) {
    auto fail = [&](const char* what, int e) {
        if (err) *err = std::string(what) + ": " + error_text(e);
        if (fd_ >= 0) { sock_close(fd_); fd_ = -1; }
        return false;
    };
    if (!winsock_up()) return fail("WSAStartup", sock_error());
    fd_ = to_fd(::socket(AF_INET, SOCK_STREAM, 0));
    if (fd_ < 0) return fail("socket", sock_error());
    using S = decltype(::socket(0, 0, 0));
#if defined(_WIN32)
    // No option on Windows.  SO_REUSEADDR there would let another process take the port; SO_EXCLUSIVEADDRUSE (used up
    // to pkg72) keeps the port from being bound again while any connection of the last run is in TIME_WAIT, up to
    // 4 minutes after the emulator ended ("bind: Only one usage of each socket address ... (10048)" on the next start).
    // The default allows a new listener then, and other users' sockets still cannot take it.
#else
    set_opt(fd_, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) return fail("bad address", EINVAL);
    if (::bind(S(fd_), reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        const int e = sock_error();
#if defined(_WIN32)
        const bool in_use = e == WSAEADDRINUSE || e == WSAEACCES;
#else
        const bool in_use = e == EADDRINUSE;
#endif
        if (in_use && err) {
            fail("bind", e);
            *err = "port " + std::to_string(port) + " is in use (" + *err + ").  Most often another rs7000_boot is still "
                   "running (Task Manager: end rs7000_boot.exe; or netstat -ano | findstr :" + std::to_string(port) +
                   " shows the process ID).  After an older version ended, Windows may also hold the port for up to "
                   "4 minutes.  Or use another port: --panel-port 8766";
            return false;
        }
        return fail("bind", e);
    }
    if (::listen(S(fd_), 8) != 0) return fail("listen", sock_error());
    if (!set_nonblock(fd_)) return fail("nonblock", sock_error());
    socklen_t len = sizeof a;
    getsockname(S(fd_), reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    host_ = host;
    return true;
}

size_t WsServer::clients() const {
    size_t n = 0;
    for (auto& c : clients_) if (c.fd >= 0 && c.ws && !c.closing) ++n;
    return n;
}

void WsServer::accept_new() {
    for (;;) {
        const intptr_t fd = to_fd(::accept(decltype(::socket(0, 0, 0))(fd_), nullptr, nullptr));
        if (fd < 0) return;
        if (!set_nonblock(fd)) { sock_close(fd); continue; }
        set_opt(fd, IPPROTO_TCP, TCP_NODELAY, 1);
        if (clients_.size() >= 16) { sock_close(fd); stats_.rejected++; continue; }
        Client c;
        c.fd = fd;
        c.id = next_id_++;
        clients_.push_back(std::move(c));
        stats_.accepted++;
    }
}

void WsServer::drop(Client& c) {
    if (c.fd < 0) return;
    sock_close(c.fd);
    c.fd = -1;
    if (c.ws && on_close) on_close(c.id);
}

void WsServer::queue(Client& c, const std::string& bytes) {
    if (c.fd < 0) return;
    c.out += bytes;
    if (c.out.size() > kMaxBacklog) { stats_.dropped_slow++; drop(c); }
}

void WsServer::flush(Client& c) {
    while (c.fd >= 0 && !c.out.empty()) {
        const size_t want = std::min<size_t>(c.out.size(), 1u << 30);
        const ssize_t_ n = ::send(decltype(::socket(0, 0, 0))(c.fd), c.out.data(), len_t(want), kNoSignal);
        if (n > 0) { c.out.erase(0, size_t(n)); stats_.bytes_tx += uint64_t(n); continue; }
        if (n < 0) { const int e = sock_error(); if (would_block(e) || interrupted(e)) break; }
        drop(c);
        return;
    }
    if (c.fd >= 0 && c.out.empty() && c.want_close_after_flush) drop(c);
}

// ---------------------------------------------------------------------------------------------- HTTP head
bool WsServer::handle_head(Client& c) {
    const size_t end = c.in.find("\r\n\r\n");
    if (end == std::string::npos) {
        if (c.in.size() > kMaxHead) { stats_.rejected++; drop(c); }
        return false;
    }
    const std::string head = c.in.substr(0, end);
    c.in.erase(0, end + 4);

    auto reply = [&](const std::string& status, const std::string& extra, const std::string& body, const char* type = "text/plain; charset=utf-8") {
        std::string r = "HTTP/1.1 " + status + "\r\nContent-Type: " + type + "\r\nContent-Length: " + std::to_string(body.size()) +
                        "\r\nConnection: close\r\nCache-Control: no-store\r\n" + extra + "\r\n" + body;
        queue(c, r);
        c.want_close_after_flush = true;
    };

    size_t eol = head.find("\r\n");
    const std::string line = head.substr(0, eol == std::string::npos ? head.size() : eol);
    std::vector<std::string> hdr_names, hdr_vals;
    while (eol != std::string::npos) {
        const size_t nx = head.find("\r\n", eol + 2);
        const std::string h = head.substr(eol + 2, nx == std::string::npos ? std::string::npos : nx - eol - 2);
        const size_t col = h.find(':');
        if (col != std::string::npos) { hdr_names.push_back(lower(trim(h.substr(0, col)))); hdr_vals.push_back(trim(h.substr(col + 1))); }
        eol = nx;
    }
    auto header = [&](const char* n) -> std::string {
        for (size_t i = 0; i < hdr_names.size(); ++i) if (hdr_names[i] == n) return hdr_vals[i];
        return std::string();
    };

    // "GET <target> HTTP/1.1"
    const size_t s1 = line.find(' '), s2 = s1 == std::string::npos ? s1 : line.find(' ', s1 + 1);
    if (s1 == std::string::npos || s2 == std::string::npos || line.compare(0, s1, "GET") != 0 || line.compare(s2 + 1, 5, "HTTP/") != 0) {
        stats_.rejected++;
        reply("400 Bad Request", "", "bad request\n");
        return true;
    }
    const std::string target = line.substr(s1 + 1, s2 - s1 - 1);

    if (lower(header("upgrade")) == "websocket" && token_list_has(header("connection"), "upgrade")) {
        const std::string key = header("sec-websocket-key");
        if (key.empty() || header("sec-websocket-version") != "13") {
            stats_.rejected++;
            reply("400 Bad Request", "Sec-WebSocket-Version: 13\r\n", "bad websocket request\n");
            return true;
        }
        if (!origin_allowed(header("origin"))) {
            stats_.rejected++;
            reply("403 Forbidden", "", "origin not allowed\n");
            return true;
        }
        queue(c, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + ws_accept_key(key) + "\r\n\r\n");
        c.ws = true;
        stats_.upgrades++;
        if (on_open) on_open(c.id);
        return true;
    }

    const size_t q = target.find('?');
    const std::string path = target.substr(0, q);
    if (!page_.empty() && (path == "/" || path == "/index.html")) {
        if (q == std::string::npos) {
            std::string hostport = header("host");
            if (hostport.empty()) hostport = host_ + ":" + std::to_string(port_);
            reply("302 Found", "Location: /?ws=ws://" + hostport + "/\r\n", "");
        } else {
            stats_.pages++;
            reply("200 OK", "", page_, "text/html; charset=utf-8");
        }
        return true;
    }
    reply("404 Not Found", "", "not found\n");
    return true;
}

// ---------------------------------------------------------------------------------------------- frames
bool WsServer::handle_frames(Client& c) {
    for (;;) {
        if (c.fd < 0 || c.closing) return false;
        const std::string& b = c.in;
        if (b.size() < 2) return false;
        const uint8_t b0 = uint8_t(b[0]), b1 = uint8_t(b[1]);
        const bool fin = b0 & 0x80;
        const uint8_t op = b0 & 15;
        const bool masked = b1 & 0x80;
        uint64_t len = b1 & 0x7F;
        size_t pos = 2;
        if (b0 & 0x70) { drop(c); return false; }              // reserved bits: no extensions negotiated
        if (!masked) { drop(c); return false; }                // clients must mask
        if (len == 126) {
            if (b.size() < 4) return false;
            len = (uint64_t(uint8_t(b[2])) << 8) | uint8_t(b[3]);
            pos = 4;
        } else if (len == 127) {
            if (b.size() < 10) return false;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | uint8_t(b[2 + i]);
            pos = 10;
        }
        if (len > kMaxMessage) { drop(c); return false; }
        if (b.size() < pos + 4 + len) return false;
        uint8_t mask[4];
        for (int i = 0; i < 4; ++i) mask[i] = uint8_t(b[pos + i]);
        pos += 4;
        std::string payload(size_t(len), '\0');
        for (size_t i = 0; i < len; ++i) payload[i] = char(uint8_t(b[pos + i]) ^ mask[i & 3]);
        c.in.erase(0, pos + size_t(len));
        stats_.frames_rx++;

        if (op >= 8) {                                          // control frames: must not be fragmented, <= 125 bytes
            if (!fin || len > 125) { drop(c); return false; }
            if (op == 9) { queue(c, frame(10, payload)); stats_.frames_tx++; }
            else if (op == 8) {
                queue(c, frame(8, payload.size() >= 2 ? payload.substr(0, 2) : std::string()));
                c.closing = true;
                c.want_close_after_flush = true;
                return false;
            }
            continue;
        }
        if (op == 0) {                                          // continuation
            if (c.msg_op == 0) { drop(c); return false; }
        } else if (op == 1 || op == 2) {
            if (c.msg_op != 0) { drop(c); return false; }
            c.msg_op = op;
            c.msg.clear();
        } else { drop(c); return false; }
        c.msg += payload;
        if (c.msg.size() > kMaxMessage) { drop(c); return false; }
        if (fin) {
            const uint8_t mop = c.msg_op;
            std::string m = std::move(c.msg);
            c.msg.clear();
            c.msg_op = 0;
            if (mop == 1 && on_text) on_text(c.id, m);
        }
    }
}

// ---------------------------------------------------------------------------------------------- poll
void WsServer::service(Client& c) {
    char buf[8192];
    for (;;) {
        if (c.fd < 0) return;
        const ssize_t_ n = ::recv(decltype(::socket(0, 0, 0))(c.fd), buf, sizeof buf, 0);
        if (n > 0) {
            stats_.bytes_rx += uint64_t(n);
            if (!c.closing && !c.want_close_after_flush) c.in.append(buf, size_t(n));
            // A4000 change: hand on whole frames as they arrive, so a client that sends many large messages back to back (a
            // file upload) is not dropped for having more than one message's worth waiting
            if (c.ws && c.in.size() > kMaxMessage / 2) handle_frames(c);
            if (c.in.size() > kMaxHead + kMaxMessage + 16) { drop(c); return; }
            continue;
        }
        if (n == 0) { drop(c); return; }
        const int e = sock_error();
        if (would_block(e)) break;
        if (interrupted(e)) continue;
        drop(c);
        return;
    }
    if (c.fd >= 0 && !c.ws && !c.want_close_after_flush) {
        handle_head(c);
    }
    if (c.fd >= 0 && c.ws) handle_frames(c);
    flush(c);
}

void WsServer::poll() {
    if (fd_ < 0) return;
    accept_new();
    // Callbacks may broadcast, which only appends to client buffers, so indexing is stable during the loop.
    for (size_t i = 0; i < clients_.size(); ++i) service(clients_[i]);
    clients_.erase(std::remove_if(clients_.begin(), clients_.end(), [](const Client& c) { return c.fd < 0; }), clients_.end());
}

void WsServer::broadcast_text(const std::string& s) {
    const std::string f = frame(1, s);
    for (auto& c : clients_) if (c.fd >= 0 && c.ws && !c.closing) { queue(c, f); stats_.frames_tx++; }
    for (auto& c : clients_) flush(c);
}

bool WsServer::send_text(int id, const std::string& s) {
    for (auto& c : clients_) {
        if (c.id == id && c.fd >= 0 && c.ws && !c.closing) { queue(c, frame(1, s)); stats_.frames_tx++; flush(c); return true; }
    }
    return false;
}

bool WsServer::send_binary(int id, const std::string& bytes) {
    for (auto& c : clients_) {
        if (c.id == id && c.fd >= 0 && c.ws && !c.closing) { queue(c, frame(2, bytes)); stats_.frames_tx++; flush(c); return true; }
    }
    return false;
}

size_t WsServer::backlog(int id) const {
    for (const auto& c : clients_) if (c.id == id && c.fd >= 0) return c.out.size();
    return 0;
}

void WsServer::close_client(int id) {
    for (auto& c : clients_) {
        if (c.id == id && c.fd >= 0) {
            if (c.ws) queue(c, frame(8, std::string("\x03\xe8", 2)));
            c.closing = true;
            c.want_close_after_flush = true;
            flush(c);
        }
    }
}

}  // namespace rs7000lcd
