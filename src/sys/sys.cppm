export module fsus.sys;

import std;
import fsus.types;

export namespace fsus::sys {

struct StatInfo {
    bool exists = false;
    bool is_regular = false;
    bool is_directory = false;
    bool is_symlink = false;
    std::uint32_t mode = 0;
    std::uint64_t size = 0;
    std::int64_t mtime_unix_ms = 0;
    std::uint64_t inode = 0;
};

// OS CSPRNG entropy (arc4random_buf / getentropy)
void fill_entropy(std::span<std::uint8_t> buf);

// Environment & Process helpers
[[nodiscard]] std::optional<std::string> getenv_opt(std::string_view name);
[[nodiscard]] std::vector<std::pair<std::string, std::string>> environ_list();
[[nodiscard]] std::int32_t current_pid() noexcept;
void install_termination_handlers(std::atomic<bool>* stop_flag) noexcept;

// Capability-safe POSIX File Descriptor & Directory Descriptor wrappers (openat / unlinkat / renameat / fsync)
class FileFd {
public:
    FileFd() noexcept = default;
    explicit FileFd(int fd) noexcept : fd_(fd) {}
    ~FileFd();
    FileFd(const FileFd&) = delete;
    FileFd& operator=(const FileFd&) = delete;
    FileFd(FileFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    FileFd& operator=(FileFd&& other) noexcept;

    [[nodiscard]] int native() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    int release() noexcept { return std::exchange(fd_, -1); }
    void close() noexcept;

    [[nodiscard]] std::vector<std::uint8_t> read_all(std::size_t max_bytes = 64 * 1024 * 1024) const;
    [[nodiscard]] std::size_t pread_exact(std::span<std::uint8_t> dst, std::uint64_t offset) const;
    void write_all(std::span<const std::uint8_t> src) const;
    void pwrite_all(std::span<const std::uint8_t> src, std::uint64_t offset) const;
    void fsync_data() const;
    [[nodiscard]] StatInfo fstat_info() const;
    void fchmod_mode(std::uint32_t mode) const;

private:
    int fd_ = -1;
};

class DirFd {
public:
    DirFd() noexcept = default;
    explicit DirFd(int fd) noexcept : fd_(fd) {}
    ~DirFd();
    DirFd(const DirFd&) = delete;
    DirFd& operator=(const DirFd&) = delete;
    DirFd(DirFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    DirFd& operator=(DirFd&& other) noexcept;

    [[nodiscard]] static DirFd open_dir(std::string_view abs_path, bool create_0700 = false, bool require_0700 = false);

    [[nodiscard]] int native() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    void close() noexcept;

    [[nodiscard]] FileFd open_readonly_no_follow(std::string_view rel_name) const;
    [[nodiscard]] FileFd create_exclusive_0600(std::string_view rel_name) const;
    [[nodiscard]] FileFd open_readwrite_no_follow(std::string_view rel_name, bool create_0600 = false) const;
    [[nodiscard]] DirFd open_subdir_no_follow(std::string_view rel_name, bool create_0700 = false) const;
    [[nodiscard]] StatInfo stat_no_follow(std::string_view rel_name) const;
    void atomic_write_file(std::string_view rel_name, std::span<const std::uint8_t> content) const;
    void rename_within(std::string_view from_rel, std::string_view to_rel) const;
    bool unlink_file(std::string_view rel_name) const;
    void fsync_dir() const;
    [[nodiscard]] std::vector<std::string> list_entries() const;

private:
    int fd_ = -1;
};

[[nodiscard]] StatInfo stat_path(std::string_view path, bool follow_symlinks = false);
[[nodiscard]] std::vector<std::uint8_t> read_file_secure_0600(std::string_view abs_path, std::size_t max_bytes = 65536);

// Blocking / Timeout Socket (used by PostgreSQL v3 Wire Protocol client)
class BlockingSocket {
public:
    BlockingSocket() noexcept = default;
    explicit BlockingSocket(int fd) noexcept : fd_(fd) {}
    ~BlockingSocket();
    BlockingSocket(const BlockingSocket&) = delete;
    BlockingSocket& operator=(const BlockingSocket&) = delete;
    BlockingSocket(BlockingSocket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    BlockingSocket& operator=(BlockingSocket&& other) noexcept;

    [[nodiscard]] static BlockingSocket connect_tcp(std::string_view host, std::uint16_t port, int timeout_ms = 5000);
    [[nodiscard]] static BlockingSocket connect_unix(std::string_view socket_path, int timeout_ms = 5000);

    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int native() const noexcept { return fd_; }
    void close() noexcept;

    void set_timeout_ms(int timeout_ms);
    void write_all(std::span<const std::uint8_t> data);
    void writev_all(std::span<const std::span<const std::uint8_t>> buffers);
    void read_exact(std::span<std::uint8_t> dst);
    [[nodiscard]] bool poll_readable(int timeout_ms) const;

private:
    int fd_ = -1;
};

// Non-blocking Socket + Scatter-Gather writev + sendfile + kqueue/epoll Event Multiplexer (used by HTTP/WS Engine)
struct IoSpan {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
};

struct AcceptedClient {
    int fd = -1;
    std::string remote_ip;
    std::uint16_t remote_port = 0;
    bool is_loopback = false;
};

class EventPoller {
public:
    struct Event {
        int fd = -1;
        std::uint64_t user_data = 0;
        bool readable = false;
        bool writable = false;
        bool hangup_or_error = false;
    };

    EventPoller();
    ~EventPoller();
    EventPoller(const EventPoller&) = delete;
    EventPoller& operator=(const EventPoller&) = delete;

    void add_or_modify(int fd, std::uint64_t user_data, bool want_read, bool want_write);
    void remove(int fd) noexcept;
    void wake() noexcept;
    [[nodiscard]] std::size_t wait(std::span<Event> out_events, int timeout_ms);

private:
    int poll_fd_ = -1;
    int wake_read_fd_ = -1;
    int wake_write_fd_ = -1;
};

[[nodiscard]] int create_nonblocking_listener(std::string_view bind_host, std::uint16_t port, int backlog = 1024);
[[nodiscard]] std::uint16_t socket_local_port(int fd);
[[nodiscard]] std::optional<AcceptedClient> accept_nonblocking(int listener_fd);
[[nodiscard]] std::ptrdiff_t recv_nonblocking(int fd, std::span<std::uint8_t> buf, bool& would_block) noexcept;
[[nodiscard]] std::ptrdiff_t writev_nonblocking(int fd, std::span<const IoSpan> spans, bool& would_block) noexcept;
[[nodiscard]] std::ptrdiff_t sendfile_nonblocking(int sock_fd, int file_fd, std::uint64_t offset, std::size_t count, bool& would_block) noexcept;
void close_fd(int fd) noexcept;

// Subprocess execution with stdin/stdout capture and hard wall-clock timeout (for PDF toolchain & PluginWorker)
struct SubprocessResult {
    int exit_code = -1;
    bool timed_out = false;
    std::vector<std::uint8_t> stdout_bytes;
    std::vector<std::uint8_t> stderr_bytes;
};

[[nodiscard]] SubprocessResult run_subprocess(
    std::string_view executable,
    std::span<const std::string> args,
    std::span<const std::pair<std::string, std::string>> env,
    std::span<const std::uint8_t> stdin_bytes,
    int timeout_ms,
    std::size_t max_output_bytes = 32 * 1024 * 1024);

} // namespace fsus::sys
