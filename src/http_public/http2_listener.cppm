export module fsus.http2.listener;

import std;
import fsus.http;

export namespace fsus::http2 {

// Experimental cleartext prior-knowledge listener. The bind address is
// intentionally not configurable. The shared HTTP server must outlive it.
class LoopbackListener {
public:
    LoopbackListener(http::HttpServer& server, std::uint16_t port);
    ~LoopbackListener();
    LoopbackListener(const LoopbackListener&) = delete;
    LoopbackListener& operator=(const LoopbackListener&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept;
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace fsus::http2
