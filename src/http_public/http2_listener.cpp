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
    static constexpr std::size_t InputCap = 2 * (DefaultMaxFramePayload + FrameHeaderSize);
    struct ExportTicket {
        std::stop_source stop;
        std::size_t bytes = 0;
        // Pending accounting is held exactly once, under jobs_mutex.
        bool pending = true;
    };
    struct Peer {
        // Leave receive storage uninitialized: only bytes written by recv
        // or copied in during the protocol handoff are exposed to the parser.
        Peer() {}
        Fd socket;
        std::string remote_ip;
        std::array<std::uint8_t, InputCap> input;
        std::size_t input_end = 0;
        std::size_t consumed = 0;
        Clock::time_point accepted = Clock::now();
        Clock::time_point progress = accepted;
        Connection connection;
        OutputQueue output;
        std::unordered_map<std::uint32_t, std::shared_ptr<ExportTicket>> exports;
        bool prefaced = false;
        bool closing = false;
    };

    struct Job {
        std::uint64_t peer = 0;
        std::uint32_t stream = 0;
        http::Request request;
        std::optional<http::Router::MatchResult> admitted_match;
        std::size_t bytes = 0;
    };
    struct Result {
        std::uint64_t peer;
        std::uint32_t stream;
        http::Response response;
    };
    static constexpr std::size_t DispatchCap = 16;
    static constexpr std::size_t DispatchBodyCap = 8 * 1024 * 1024;

    http::HttpServer& server;
    Fd listener;
    sys::EventPoller poller;
    std::uint16_t port_number = 0;
    std::unordered_map<std::uint64_t, std::unique_ptr<Peer>> clients;
    std::uint64_t serial = 0;
    std::mutex incoming_mutex;
    std::vector<std::unique_ptr<Peer>> incoming;
    bool accepting_handoffs = true;
    std::mutex jobs_mutex;
    std::condition_variable jobs_ready;
    std::deque<Job> jobs;
    std::deque<Result> completed;
    std::deque<Result> pending_results;
    std::size_t dispatched = 0;
    std::size_t dispatch_bytes = 0;
    bool dispatch_stopping = false;
    std::vector<std::jthread> dispatchers;
    std::jthread worker;
    struct ExportCompletionGate {
        std::mutex mutex;
        Impl* owner;
    };
    const std::shared_ptr<ExportCompletionGate> export_gate{
        std::shared_ptr<ExportCompletionGate>(new ExportCompletionGate{{}, this})};

    Impl(http::HttpServer& shared, std::optional<std::uint16_t> port) : server(shared) {
        if (port) {
            listener.fd = sys::create_nonblocking_listener("127.0.0.1", *port, 32);
            port_number = sys::socket_local_port(listener.fd);
            poller.add_or_modify(listener.fd, 0, true, false);
        }
        dispatchers.reserve(2);
        try {
            for (unsigned i = 0; i < 2; ++i) {
                dispatchers.emplace_back([this] {
                    try { dispatch_loop(); }
                    catch (...) {
                        {
                            std::lock_guard lock(jobs_mutex);
                            dispatch_stopping = true;
                        }
                        jobs_ready.notify_all();
                        poller.wake();
                    }
                });
            }
            worker = std::jthread([this](std::stop_token stop) {
                try { run(stop); }
                catch (const std::exception& e) {
                    std::cerr << "[fsusblog-h2c] experimental listener stopped: " << e.what() << '\n';
                }
                for (const auto& [id, peer] : clients) cancel_bulk_exports(*peer);
                clients.clear();
                std::lock_guard lock(incoming_mutex);
                accepting_handoffs = false;
                incoming.clear();
            });
        } catch (...) {
            stop_dispatchers();
            throw;
        }
    }

    void stop_dispatchers() noexcept {
        {
            std::lock_guard lock(jobs_mutex);
            dispatch_stopping = true;
            jobs.clear();
        }
        jobs_ready.notify_all();
        dispatchers.clear();
    }

    void stop() noexcept {
        if (!worker.joinable()) return;
        {
            std::lock_guard lock(incoming_mutex);
            accepting_handoffs = false;
        }
        worker.request_stop();
        poller.wake();
        worker.join();
        {
            std::lock_guard lock(export_gate->mutex);
            export_gate->owner = nullptr;
        }
        stop_dispatchers();
        if (listener.fd >= 0) sys::close_fd(listener.fd);
        listener.fd = -1;
    }

    bool enqueue(std::uint64_t peer, std::uint32_t stream, http::Request& request,
                 std::optional<http::Router::MatchResult>& admitted_match) {
        const auto bytes = request.body.capacity();
        {
            std::lock_guard lock(jobs_mutex);
            if (dispatch_stopping || dispatched >= DispatchCap || bytes > DispatchBodyCap - dispatch_bytes) {
                return false;
            }
            jobs.push_back(Job{peer, stream, std::move(request), std::move(admitted_match), bytes});
            ++dispatched;
            dispatch_bytes += bytes;
        }
        jobs_ready.notify_one();
        return true;
    }

    void cancel_bulk_export(const std::shared_ptr<ExportTicket>& ticket) noexcept {
        {
            std::lock_guard lock(jobs_mutex);
            if (ticket->pending) {
                ticket->pending = false;
                --dispatched;
                dispatch_bytes -= ticket->bytes;
            }
        }
        ticket->stop.request_stop();
    }

    void cancel_bulk_exports(Peer& peer) noexcept {
        for (const auto& [stream, ticket] : peer.exports) cancel_bulk_export(ticket);
        peer.exports.clear();
    }

    bool enqueue_bulk_export(std::uint64_t peer, Peer& client, std::uint32_t stream, http::Request& request,
                             http::Router::MatchResult& admitted_match) {
        auto ticket = std::make_shared<ExportTicket>();
        ticket->bytes = request.body.capacity();
        client.exports.emplace(stream, ticket);
        {
            std::lock_guard lock(jobs_mutex);
            if (dispatch_stopping || dispatched >= DispatchCap || ticket->bytes > DispatchBodyCap - dispatch_bytes) {
                client.exports.erase(stream);
                return false;
            }
            ++dispatched;
            dispatch_bytes += ticket->bytes;
        }
        try {
            auto complete = [gate = export_gate, peer, stream, ticket](http::Response response) {
                try {
                    enforce_response_limits(response);
                } catch (...) {
                    response = http::Response{};
                    response.status = 500;
                }
                std::lock_guard gate_lock(gate->mutex);
                if (auto* self = gate->owner) {
                    {
                        std::lock_guard lock(self->jobs_mutex);
                        if (!ticket->pending) return;
                        ticket->pending = false;
                        self->dispatch_bytes -= ticket->bytes;
                        if (self->dispatch_stopping) {
                            --self->dispatched;
                            return;
                        }
                        try {
                            self->completed.push_back(Result{peer, stream, std::move(response)});
                        } catch (...) {
                            --self->dispatched;
                            self->dispatch_stopping = true;
                            self->jobs_ready.notify_all();
                        }
                    }
                    self->poller.wake();
                }
            };
            if (server.enqueue_admitted_bulk_export(std::move(request), std::move(admitted_match),
                                                    ticket->stop.get_token(), std::move(complete))) return true;
        } catch (...) {}
        cancel_bulk_export(ticket);
        client.exports.erase(stream);
        return false;
    }

    static void enforce_response_limits(http::Response& response) {
        if (response.sendfile_fd >= 0) {
            sys::close_fd(response.sendfile_fd);
            response.sendfile_fd = -1;
            response = http::Response::text("File delivery is unavailable on the experimental HTTP/2 listener.", 501);
        } else if (std::max(response.shared_body.size(), response.owned_body.capacity()) > Connection::BufferedBodyCap) {
            response = http::Response::text("Experimental HTTP/2 response budget exceeded.", 503);
        }
    }

    void dispatch_loop() {
        for (;;) {
            Job job;
            {
                std::unique_lock lock(jobs_mutex);
                jobs_ready.wait(lock, [&] { return dispatch_stopping || !jobs.empty(); });
                if (dispatch_stopping) return;
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            http::Response response;
            try {
                response = job.admitted_match
                    ? server.resume_admitted_read(job.request, *job.admitted_match)
                    : server.dispatch_through_pipeline(job.request);
                enforce_response_limits(response);
            } catch (...) {
                response = http::Response::text("HTTP/2 request dispatch failed.", 500);
            }
            job.request = {};
            {
                std::lock_guard lock(jobs_mutex);
                dispatch_bytes -= job.bytes;
                if (dispatch_stopping) return;
                completed.push_back(Result{job.peer, job.stream, std::move(response)});
            }
            poller.wake();
        }
    }

    void arm(std::uint64_t id, const Peer& peer) {
        poller.add_or_modify(peer.socket.fd, id, !peer.closing && peer.output.can_accept(),
                             !peer.output.empty());
    }

    void apply_completions() {
        {
            std::lock_guard lock(jobs_mutex);
            while (!completed.empty()) {
                pending_results.push_back(std::move(completed.front()));
                completed.pop_front();
            }
        }
        for (auto it = pending_results.begin(); it != pending_results.end();) {
            const auto id = it->peer;
            if (auto peer_it = clients.find(id); peer_it != clients.end() && !peer_it->second->closing) {
                auto& peer = *peer_it->second;
                peer.exports.erase(it->stream);
                if (!peer.output.can_accept()) { ++it; continue; }
                const Connection::Sink sink = [&](auto header, auto payload, const Connection::Owner& owner) {
                    return peer.output.push(header, payload, owner);
                };
                try {
                    if (!peer.connection.complete(it->stream, std::move(it->response), sink) ||
                        !drive(id, peer, false, false)) {
                        remove(id);
                    } else {
                        arm(id, peer);
                    }
                } catch (const std::exception&) {
                    remove(id);
                }
            }
            it = pending_results.erase(it);
            std::lock_guard lock(jobs_mutex);
            --dispatched;
        }
    }

    void remove(std::uint64_t id) {
        auto it = clients.find(id);
        if (it == clients.end()) return;
        cancel_bulk_exports(*it->second);
        poller.remove(it->second->socket.fd);
        clients.erase(it);
    }

    void adopt(int fd, std::string remote, std::vector<std::uint8_t> initial) noexcept {
        Fd guard;
        guard.fd = fd;
        try {
            {
                std::lock_guard lock(incoming_mutex);
                if (!accepting_handoffs || incoming.size() >= 16 || initial.size() > InputCap) return;
                auto peer = std::make_unique<Peer>();
                peer->socket.fd = std::exchange(guard.fd, -1);
                peer->remote_ip = std::move(remote);
                std::ranges::copy(initial, peer->input.begin());
                peer->input_end = initial.size();
                incoming.push_back(std::move(peer));
            }
            poller.wake();
        } catch (...) {
            // Ownership stays with the guard or a peer, even on allocation failure.
        }
    }

    void apply_handoffs() {
        std::vector<std::unique_ptr<Peer>> ready;
        {
            std::lock_guard lock(incoming_mutex);
            ready.swap(incoming);
        }
        for (auto& peer : ready) {
            if (clients.size() >= 16) return;
            const auto id = ++serial;
            auto [it, inserted] = clients.emplace(id, std::move(peer));
            if (!inserted) continue;
            try {
                if (drive(id, *it->second, false, false)) arm(id, *it->second);
                else remove(id);
            } catch (...) {
                remove(id);
            }
        }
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
            const auto id = ++serial;
            poller.add_or_modify(peer->socket.fd, id, true, false);
            clients.emplace(id, std::move(peer));
        }
    }

    bool drive(std::uint64_t peer_id, Peer& p, bool readable, bool writable) {
        const int fd = p.socket.fd;
        const Connection::Sink sink = [&](auto header, auto payload, const Connection::Owner& owner) {
            return p.output.push(header, payload, owner);
        };
        const Connection::Dispatch dispatch = [&](std::uint32_t stream, http::Request& request) -> std::optional<http::Response> {
            request.remote_ip = p.remote_ip;
            request.peer_is_loopback = true;
            std::optional<http::Router::MatchResult> admitted;
            auto lane = http::WorkerLane::None;
            if (auto response = server.try_inline_read(request, admitted, lane)) {
                enforce_response_limits(*response);
                return response;
            }
            if (lane == http::WorkerLane::BulkExport) {
                if (admitted && enqueue_bulk_export(peer_id, p, stream, request, *admitted)) return std::nullopt;
                auto response = http::Response::text("Bulk export capacity busy.", 503);
                response.set_header("Retry-After", "1");
                response.set_no_store();
                return response;
            }
            if (enqueue(peer_id, stream, request, admitted)) return std::nullopt;
            return http::Response::text("HTTP/2 dispatch queue is full.", 503);
        };
        const OutputQueue::Write writer = [&](auto spans, bool& blocked) {
            return sys::writev_nonblocking(fd, spans, blocked);
        };

        const auto buffered = p.input_end - p.consumed;
        if (readable && !p.closing && p.output.can_accept() && buffered < InputCap) {
            const auto limit = std::min<std::size_t>(DefaultMaxFramePayload, InputCap - buffered);
            if (buffered == 0) {
                p.input_end = p.consumed = 0;
            } else if (limit > InputCap - p.input_end) {
                std::memmove(p.input.data(), p.input.data() + p.consumed, buffered);
                p.input_end = buffered;
                p.consumed = 0;
            }
            bool blocked = false;
            const auto n = sys::recv_nonblocking(fd, std::span(p.input).subspan(p.input_end, limit), blocked);
            if (n < 0 && !blocked) return false;
            if (n == 0 && !blocked) p.closing = true;
            if (n > 0) {
                p.input_end += static_cast<std::size_t>(n);
                p.progress = Clock::now();
            }
        }

        if (!p.prefaced && !p.closing) {
            const auto state = probe_preface(std::span(p.input).first(p.input_end));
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
            while (p.consumed < p.input_end && p.output.can_accept()) {
                FrameView frame;
                const auto state = read_frame(std::span(p.input).subspan(p.consumed, p.input_end - p.consumed),
                                              DefaultMaxFramePayload, frame);
                if (state == FrameState::Incomplete) break;
                if (state == FrameState::TooLarge) {
                    // Report a frame-size violation without waiting for its body.
                    p.connection.reject_frame_size(sink);
                    p.closing = true;
                    break;
                }
                p.consumed += frame.wire_size();
                if (!p.connection.accept(frame, sink, dispatch)) { p.closing = true; break; }
                // A valid RST_STREAM has released the protocol stream. Drop work
                // still queued for it and suppress a late result if it was running.
                constexpr std::uint8_t rst_stream_frame = 3;
                if (frame.type == rst_stream_frame && frame.payload.size() == 4) {
                    if (auto it = p.exports.find(frame.stream_id); it != p.exports.end()) {
                        cancel_bulk_export(it->second);
                        p.exports.erase(it);
                    }
                }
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
                        !drive(id, peer, event.readable, event.writable)) {
                        remove(id);
                    } else {
                        arm(id, peer);
                    }
                } catch (const std::exception&) {
                    remove(id);
                }
            }
            apply_handoffs();
            apply_completions();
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

LoopbackListener::LoopbackListener(http::HttpServer& server, std::optional<std::uint16_t> port)
    : impl_(std::make_unique<Impl>(server, port)) {}
LoopbackListener::~LoopbackListener() = default;
std::uint16_t LoopbackListener::port() const noexcept { return impl_->port_number; }
void LoopbackListener::stop() noexcept { impl_->stop(); }
void LoopbackListener::adopt(int fd, std::string remote, std::vector<std::uint8_t> initial) noexcept {
    impl_->adopt(fd, std::move(remote), std::move(initial));
}

} // namespace fsus::http2
