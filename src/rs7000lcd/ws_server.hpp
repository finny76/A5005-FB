// Minimal single-threaded WebSocket (RFC 6455) server for the front-panel bridge.
//
// Everything is non-blocking and driven by poll(): accept, HTTP upgrade handshake, framing (text, binary,
// fragmentation, ping/pong, close), and optionally one static HTML page for plain GET requests so the UI can be
// opened straight from the emulator (http://localhost:PORT/).  POSIX sockets, or Winsock on Windows.
//
// Not a general web server: one connection state machine per client, 64 KiB request head limit, 1 MiB message
// limit, no TLS, no extensions, no subprotocols.  It binds to 127.0.0.1 by default and rejects browser origins
// other than localhost, 127.0.0.1, [::1] and "null" (file://), so another web page cannot drive the panel.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rs7000lcd {

std::string base64_encode(const uint8_t* data, size_t n);
inline std::string base64_encode(const std::vector<uint8_t>& v) { return base64_encode(v.data(), v.size()); }
std::vector<uint8_t> sha1(const uint8_t* data, size_t n);                  // 20 bytes
std::string ws_accept_key(const std::string& client_key);                  // Sec-WebSocket-Accept value

class WsServer {
public:
    WsServer() = default;
    ~WsServer();
    WsServer(const WsServer&) = delete;
    WsServer& operator=(const WsServer&) = delete;

    // port 0 picks a free port (see port()).  `host` is a numeric IPv4 address.
    bool listen(uint16_t port, std::string* err, const std::string& host = "127.0.0.1");
    bool listening() const { return fd_ >= 0; }
    uint16_t port() const { return port_; }
    void close_all();

    // Accept, read, parse, flush.  Never blocks.
    void poll();

    size_t clients() const;                                  // connections that finished the WebSocket handshake
    void broadcast_text(const std::string& s);
    bool send_text(int id, const std::string& s);
    bool send_binary(int id, const std::string& bytes);     // one binary message (opcode 2)
    // Bytes queued for a client but not yet accepted by the socket (0 if unknown/closed).  Lets a sender skip
    // optional data (audio) for a slow client instead of letting the backlog grow until the client is dropped.
    size_t backlog(int id) const;
    void close_client(int id);

    // Served for GET / (and /index.html) when set.  A request without a query string is redirected to
    // "/?ws=ws://host:port/" so the page connects back to this server by itself.
    void set_page(std::string html) { page_ = std::move(html); }

    std::function<void(int id)> on_open;
    std::function<void(int id, const std::string& text)> on_text;
    std::function<void(int id)> on_close;

    struct Stats {
        uint64_t accepted = 0, upgrades = 0, rejected = 0, pages = 0;
        uint64_t frames_rx = 0, frames_tx = 0, bytes_rx = 0, bytes_tx = 0, dropped_slow = 0;
    };
    const Stats& stats() const { return stats_; }

    static constexpr size_t kMaxHead = 64 * 1024;
    static constexpr size_t kMaxMessage = 1024 * 1024;
    static constexpr size_t kMaxBacklog = 8 * 1024 * 1024;

    // Exposed for tests: encode one unmasked server frame / check an Origin header value.
    static std::string frame(uint8_t opcode, const std::string& payload);
    static bool origin_allowed(const std::string& origin);

private:
    struct Client {
        intptr_t fd = -1;                                  // socket (a SOCKET on Windows; -1 = closed)
        int id = 0;
        bool ws = false, closing = false;
        std::string in, out, msg;
        uint8_t msg_op = 0;
        bool want_close_after_flush = false;
    };
    void accept_new();
    void service(Client& c);
    bool handle_head(Client& c);
    bool handle_frames(Client& c);
    void flush(Client& c);
    void drop(Client& c);
    void queue(Client& c, const std::string& bytes);

    intptr_t fd_ = -1;
    uint16_t port_ = 0;
    std::string host_ = "127.0.0.1";
    std::string page_;
    std::vector<Client> clients_;
    int next_id_ = 1;
    Stats stats_;
};

}  // namespace rs7000lcd
