export module fsus.http;

import std;
export import fsus.http.types;

export namespace fsus::http {

class HttpServer {
public:
    HttpServer(Router& router, RequestPipelineConfig pipeline_cfg);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void bind_and_start(std::string_view host, std::uint16_t port, std::size_t io_threads = 0);
    [[nodiscard]] std::uint16_t bound_port() const noexcept;
    [[nodiscard]] std::uint16_t bound_http3_port() const noexcept;
    void run_until_stopped(std::atomic<bool>& stop_flag);
    void stop() noexcept;

    [[nodiscard]] Response dispatch_through_pipeline(Request& req);
    [[nodiscard]] HttpServerStats stats() const noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace fsus::http
