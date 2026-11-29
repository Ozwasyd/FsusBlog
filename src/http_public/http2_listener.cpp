module fsus.http2.listener;

import std;
import fsus.http;
import fsus.http2.frames;
import fsus.http2.connection;
import fsus.http2.output;
import fsus.sys;

namespace fsus::http2 {

struct LoopbackListener::Impl {
    struct Fd {
        int fd = -1;
        ~Fd() { if (fd >= 0) sys::close_fd(fd); }
        Fd() = default;
        Fd(const Fd&) = delete;
        Fd& operator=(const Fd&) = delete;
    };
    using Clock = std::chrono::steady_clock;
    struct Peer {
        Fd socket;
        std::string remote_ip;
        std::vector<std::uint8_t> input;
        std::size_t consumed = 0;
        Clock::time_point accepted = Clock::now();
        Clock::time_point progress = accepted;
        Connection connection;
        OutputQueue output;
        bool prefaced = false;
        bool closing = false;
    };

    http::HttpServer& server;
    Fd listener;
    sys::EventPoller poller;
    std::uint16_t port_number = 0;
    std::unordered_map<std::uint64_t, std::unique_ptr<Peer>> clients;
    std::uint64_t serial = 0;
    std::jthread worker;

    Impl(http::HttpServer& shared, std::uint16_t port) : server(shared) {
        listener.fd = sys::create_nonblocking_listener("127.0.0.1", port, 32);
        port_number = sys::socket_local_port(listener.fd);
        poller.add_or_modify(listener.fd, 0, true, false);
        worker = std::jthread([this](std::stop_token stop) {
            try { run(stop); }
            catch (const std::exception& e) {
                std::cerr << "[fsusblog-h2c] experimental listener stopped: " << e.what() << '\n';
            }
            clients.clear();
        });
    }

    void stop() noexcept {
        if (!worker.joinable()) return;
        worker.request_stop();
        poller.wake();
        worker.join();
        sys::close_fd(listener.fd);
        listener.fd = -1;
    }

    void remove(std::uint64_t id) {
        auto it = clients.find(id);
        if (it == clients.end()) return;
        poller.remove(it->second->socket.fd);
        clients.erase(it);
    }

    void accept_peers() {
        for (unsigned i = 0; i < 8; ++i) {
            auto client = sys::accept_nonblocking(listener.fd);
            if (!client) break;
            Fd accepted;
            accepted.fd = client->fd;
            if (!client->is_loopback || clients.size() >= 16) continue;
            auto peer = std::make_unique<Peer>();
            peer->socket.fd = std::exchange(accepted.fd, -1);
            peer->remote_ip = std::move(client->remote_ip);
            peer->input.reserve(2 * DefaultMaxFramePayload + 2 * FrameHeaderSize);
            const auto id = ++serial;
            poller.add_or_modify(peer->socket.fd, id, true, false);
            clients.emplace(id, std::move(peer));
        }
    }

    bool drive(Peer& p, bool readable, bool writable) {
        const int fd = p.socket.fd;
        const Connection::Sink sink = [&](auto header, auto payload, const Connection::Owner& owner) {
            return p.output.push(header, payload, owner);
        };
        const Connection::Dispatch dispatch = [&](http::Request& request) {
            request.remote_ip = p.remote_ip;
            request.peer_is_loopback = true;
            return server.dispatch_through_pipeline(request);
        };
        const OutputQueue::Write writer = [&](auto spans, bool& blocked) {
            return sys::writev_nonblocking(fd, spans, blocked);
        };

        const auto cap = 2 * DefaultMaxFramePayload + 2 * FrameHeaderSize;
        const auto buffered = p.input.size() - p.consumed;
        if (readable && !p.closing && p.output.can_accept() && buffered < cap) {
            std::array<std::uint8_t, DefaultMaxFramePayload> input;
            bool blocked = false;
            const auto n = sys::recv_nonblocking(fd, std::span(input).first(std::min<std::size_t>(input.size(), cap - buffered)), blocked);
            if (n < 0 && !blocked) return false;
            if (n == 0 && !blocked) p.closing = true;
            if (n > 0) {
                if (p.consumed != 0) {
                    p.input.erase(p.input.begin(), p.input.begin() + static_cast<std::ptrdiff_t>(p.consumed));
                    p.consumed = 0;
                }
                p.input.insert(p.input.end(), input.begin(), input.begin() + n);
                p.progress = Clock::now();
            }
        }

        if (!p.prefaced && !p.closing) {
            const auto state = probe_preface(p.input);
            if (state == PrefaceState::NotHttp2) return false;
            if (state == PrefaceState::Match) {
                if (!p.connection.begin(sink)) return false;
                p.prefaced = true;
                p.consumed = ClientPreface.size();
            }
        }

        // Drain initial output on read as well as write events, but do not spin
        // on a blocked socket. Keep input buffered until there is queue space.
        if (writable) {
            for (unsigned i = 0; i < 32; ++i) {
                const auto result = p.output.flush(writer);
                if (result == WriteResult::Failed) return false;
                if (result != WriteResult::Progress) break;
                p.progress = Clock::now();
            }
        }
        if (p.prefaced && !p.closing) {
            while (p.consumed < p.input.size() && p.output.can_accept()) {
                FrameView frame;
                const auto state = read_frame(std::span(p.input).subspan(p.consumed), DefaultMaxFramePayload, frame);
                if (state == FrameState::Incomplete) break;
                if (state == FrameState::TooLarge) {
                    // Report a frame-size violation without waiting for its body.
                    p.connection.reject_frame_size(sink);
                    p.closing = true;
                    break;
                }
                p.consumed += frame.wire_size();
                if (!p.connection.accept(frame, sink, dispatch)) { p.closing = true; break; }
            }
            while (!p.closing && p.output.can_pump()) {
                const auto n = p.connection.pump(sink);
                if (!n) { p.closing = true; break; }
                if (*n == 0) break;
            }
        }
        return !p.closing || !p.output.empty();
    }

    void run(std::stop_token stop) {
        std::array<sys::EventPoller::Event, 64> events{};
        while (!stop.stop_requested()) {
            const auto size = poller.wait(events, 250);
            for (const auto& event : std::span(events).first(size)) {
                const auto id = event.user_data;
                if (id == 0) {
                    if (event.readable) accept_peers();
                    continue;
                }
                auto it = clients.find(id);
                if (it == clients.end()) continue;
                try {
                    auto& peer = *it->second;
                    if ((event.hangup_or_error && !event.readable && !event.writable) ||
                        !drive(peer, event.readable, event.writable)) {
                        remove(id);
                    } else {
                        poller.add_or_modify(peer.socket.fd, id, !peer.closing && peer.output.can_accept(),
                                             !peer.output.empty());
                    }
                } catch (const std::exception&) {
                    remove(id);
                }
            }
            const auto now = Clock::now();
            for (auto it = clients.begin(); it != clients.end();) {
                const auto id = it->first;
                const auto& peer = *it->second;
                ++it;
                if ((!peer.prefaced && now - peer.accepted > std::chrono::seconds(5)) ||
                    now - peer.progress > std::chrono::seconds(30)) remove(id);
            }
        }
    }

    ~Impl() { stop(); }
};

LoopbackListener::LoopbackListener(http::HttpServer& server, std::uint16_t port)
    : impl_(std::make_unique<Impl>(server, port)) {}
LoopbackListener::~LoopbackListener() = default;
std::uint16_t LoopbackListener::port() const noexcept { return impl_->port_number; }
void LoopbackListener::stop() noexcept { impl_->stop(); }

} // namespace fsus::http2
