module;

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <crt_externs.h>
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/sendfile.h>
#endif

module fsus.sys;

import std;
import fsus.types;

namespace fsus::sys {

namespace {

std::atomic<bool>* g_stop_flag = nullptr;

extern "C" void handle_term_signal(int) {
    if (g_stop_flag) {
        g_stop_flag->store(true, std::memory_order_release);
    }
}

void validate_rel_name(std::string_view rel) {
    if (rel.empty() || rel.size() > 255 || rel == "." || rel == "..") {
        throw BusinessError(Rejection::Invalid, "Invalid relative path segment.");
    }
    for (char c : rel) {
        if (c == '/' || c == '\\' || c == '\0' || static_cast<unsigned char>(c) < 0x20) {
            throw BusinessError(Rejection::Invalid, "Invalid character in relative path segment.");
        }
    }
}

StatInfo stat_from_struct(const struct stat& st) noexcept {
    StatInfo info{};
    info.exists = true;
    info.is_regular = S_ISREG(st.st_mode);
    info.is_directory = S_ISDIR(st.st_mode);
    info.is_symlink = S_ISLNK(st.st_mode);
    info.mode = static_cast<std::uint32_t>(st.st_mode & 07777);
    info.size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
    info.mtime_unix_ms = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1000LL +
                         static_cast<std::int64_t>(st.st_mtimespec.tv_nsec) / 1'000'000LL;
#else
    info.mtime_unix_ms = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000LL +
                         static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000LL;
#endif
    info.inode = static_cast<std::uint64_t>(st.st_ino);
    return info;
}

void set_cloexec_nonblock(int fd, bool nonblock) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    if (nonblock) {
        int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

void configure_socket_common(int fd) noexcept {
#if defined(SO_NOSIGPIPE)
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int nodelay = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
}

} // namespace

void fill_entropy(std::span<std::uint8_t> buf) {
#if defined(__APPLE__)
    ::arc4random_buf(buf.data(), buf.size());
#else
    std::size_t off = 0;
    while (off < buf.size()) {
        ssize_t n = ::getrandom(buf.data() + off, buf.size() - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("OS CSPRNG getrandom failed");
        }
        off += static_cast<std::size_t>(n);
    }
#endif
}

std::optional<std::string> getenv_opt(std::string_view name) {
    std::string key(name);
    const char* val = ::getenv(key.c_str());
    if (!val) return std::nullopt;
    return std::string(val);
}

std::vector<std::pair<std::string, std::string>> environ_list() {
    std::vector<std::pair<std::string, std::string>> out;
#if defined(__APPLE__)
    char** envp = *_NSGetEnviron();
#else
    extern char** environ;
    char** envp = environ;
#endif
    if (!envp) return out;
    for (char** p = envp; *p != nullptr; ++p) {
        std::string_view entry(*p);
        auto eq = entry.find('=');
        if (eq != std::string_view::npos) {
            out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
        }
    }
    return out;
}

std::int32_t current_pid() noexcept {
    return static_cast<std::int32_t>(::getpid());
}

void install_termination_handlers(std::atomic<bool>* stop_flag) noexcept {
    g_stop_flag = stop_flag;
    ::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = handle_term_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
}

FileFd::~FileFd() { close(); }

FileFd& FileFd::operator=(FileFd&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

void FileFd::close() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::vector<std::uint8_t> FileFd::read_all(std::size_t max_bytes) const {
    if (fd_ < 0) throw std::runtime_error("Invalid FileFd");
    auto st = fstat_info();
    if (!st.is_regular) throw BusinessError(Rejection::Invalid, "Expected a regular file.");
    if (st.size > max_bytes) throw BusinessError(Rejection::Invalid, "File exceeds byte budget.");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(st.size));
    std::size_t off = 0;
    while (off < out.size()) {
        ssize_t n = ::pread(fd_, out.data() + off, out.size() - off, static_cast<off_t>(off));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("pread failed");
        }
        if (n == 0) break;
        off += static_cast<std::size_t>(n);
    }
    out.resize(off);
    return out;
}

std::size_t FileFd::pread_exact(std::span<std::uint8_t> dst, std::uint64_t offset) const {
    std::size_t total = 0;
    while (total < dst.size()) {
        ssize_t n = ::pread(fd_, dst.data() + total, dst.size() - total, static_cast<off_t>(offset + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("pread failed");
        }
        if (n == 0) break;
        total += static_cast<std::size_t>(n);
    }
    return total;
}

void FileFd::write_all(std::span<const std::uint8_t> src) const {
    std::size_t off = 0;
    while (off < src.size()) {
        ssize_t n = ::write(fd_, src.data() + off, src.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("write failed");
        }
        off += static_cast<std::size_t>(n);
    }
}

void FileFd::pwrite_all(std::span<const std::uint8_t> src, std::uint64_t offset) const {
    std::size_t off = 0;
    while (off < src.size()) {
        ssize_t n = ::pwrite(fd_, src.data() + off, src.size() - off, static_cast<off_t>(offset + off));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("pwrite failed");
        }
        off += static_cast<std::size_t>(n);
    }
}

void FileFd::fsync_data() const {
    if (fd_ >= 0) {
#if defined(__APPLE__)
        if (::fcntl(fd_, F_FULLFSYNC) < 0) ::fsync(fd_);
#else
        ::fdatasync(fd_);
#endif
    }
}

StatInfo FileFd::fstat_info() const {
    struct stat st{};
    if (fd_ < 0 || ::fstat(fd_, &st) != 0) return StatInfo{};
    return stat_from_struct(st);
}

void FileFd::fchmod_mode(std::uint32_t mode) const {
    if (fd_ < 0 || ::fchmod(fd_, static_cast<mode_t>(mode)) != 0) {
        throw std::runtime_error("fchmod failed");
    }
}

DirFd::~DirFd() { close(); }

DirFd& DirFd::operator=(DirFd&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

void DirFd::close() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

DirFd DirFd::open_dir(std::string_view abs_path, bool create_0700, bool require_0700) {
    if (abs_path.empty() || abs_path.front() != '/') {
        throw std::runtime_error("Directory path must be absolute: " + std::string(abs_path));
    }
    std::string p(abs_path);
    if (create_0700) {
        std::filesystem::path fsp(p);
        if (fsp.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(fsp.parent_path(), ec);
        }
        if (::mkdir(p.c_str(), 0700) != 0 && errno != EEXIST) {
            throw std::runtime_error("Failed to create directory: " + p);
        }
    }
    int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    int fd = ::open(p.c_str(), flags);
    if (fd < 0) {
        throw std::runtime_error("Failed to open directory without symlinks: " + p);
    }
    DirFd dir(fd);
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        throw std::runtime_error("Target is not a directory: " + p);
    }
    if (create_0700 && (st.st_mode & 0777) != 0700) {
        ::fchmod(fd, 0700);
        ::fstat(fd, &st);
    }
    if (require_0700 && (st.st_mode & 0077) != 0) {
        throw std::runtime_error("Directory permissions must disallow group/other access (0700): " + p);
    }
    return dir;
}

FileFd DirFd::open_readonly_no_follow(std::string_view rel_name) const {
    validate_rel_name(rel_name);
    std::string name(rel_name);
    int fd = ::openat(fd_, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) throw BusinessError(Rejection::NotFound, "Object not found.");
        throw std::runtime_error("openat readonly failed");
    }
    FileFd out(fd);
    if (!out.fstat_info().is_regular) {
        throw BusinessError(Rejection::Invalid, "Target is not a regular file.");
    }
    return out;
}

FileFd DirFd::create_exclusive_0600(std::string_view rel_name) const {
    validate_rel_name(rel_name);
    std::string name(rel_name);
    int fd = ::openat(fd_, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (errno == EEXIST) throw BusinessError(Rejection::Conflict, "File already exists.");
        throw std::runtime_error("openat exclusive create failed");
    }
    return FileFd(fd);
}

FileFd DirFd::open_readwrite_no_follow(std::string_view rel_name, bool create_0600) const {
    validate_rel_name(rel_name);
    std::string name(rel_name);
    int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | (create_0600 ? O_CREAT : 0);
    int fd = ::openat(fd_, name.c_str(), flags, 0600);
    if (fd < 0) {
        if (errno == ENOENT) throw BusinessError(Rejection::NotFound, "Object not found.");
        throw std::runtime_error("openat readwrite failed");
    }
    return FileFd(fd);
}

DirFd DirFd::open_subdir_no_follow(std::string_view rel_name, bool create_0700) const {
    validate_rel_name(rel_name);
    std::string name(rel_name);
    if (create_0700) {
        if (::mkdirat(fd_, name.c_str(), 0700) != 0 && errno != EEXIST) {
            throw std::runtime_error("mkdirat failed");
        }
    }
    int sub = ::openat(fd_, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (sub < 0) throw std::runtime_error("openat subdir failed");
    return DirFd(sub);
}

StatInfo DirFd::stat_no_follow(std::string_view rel_name) const {
    validate_rel_name(rel_name);
    std::string name(rel_name);
    struct stat st{};
    if (::fstatat(fd_, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return StatInfo{};
    }
    return stat_from_struct(st);
}

void DirFd::atomic_write_file(std::string_view rel_name, std::span<const std::uint8_t> content) const {
    validate_rel_name(rel_name);
    std::array<std::uint8_t, 8> rnd{};
    fill_entropy(rnd);
    std::string tmp_name = std::format(".tmp.{}.{}", rel_name, to_lower_hex(rnd));
    try {
        {
            auto f = create_exclusive_0600(tmp_name);
            f.write_all(content);
            f.fsync_data();
        }
        rename_within(tmp_name, rel_name);
        fsync_dir();
    } catch (...) {
        unlink_file(tmp_name);
        throw;
    }
}

void DirFd::rename_within(std::string_view from_rel, std::string_view to_rel) const {
    validate_rel_name(from_rel);
    validate_rel_name(to_rel);
    std::string f(from_rel), t(to_rel);
    if (::renameat(fd_, f.c_str(), fd_, t.c_str()) != 0) {
        throw std::runtime_error("renameat failed");
    }
}

bool DirFd::unlink_file(std::string_view rel_name) const {
    validate_rel_name(rel_name);
    std::string name(rel_name);
    if (::unlinkat(fd_, name.c_str(), 0) == 0) return true;
    if (errno == ENOENT) return false;
    throw std::runtime_error("unlinkat failed");
}

void DirFd::fsync_dir() const {
    if (fd_ >= 0) ::fsync(fd_);
}

std::vector<std::string> DirFd::list_entries() const {
    int dup_fd = ::dup(fd_);
    if (dup_fd < 0) throw std::runtime_error("dup dirfd failed");
    DIR* dirp = ::fdopendir(dup_fd);
    if (!dirp) {
        ::close(dup_fd);
        throw std::runtime_error("fdopendir failed");
    }
    std::vector<std::string> names;
    while (struct dirent* ent = ::readdir(dirp)) {
        std::string_view n(ent->d_name);
        if (n == "." || n == "..") continue;
        names.emplace_back(n);
    }
    ::closedir(dirp);
    std::ranges::sort(names);
    return names;
}

StatInfo stat_path(std::string_view path, bool follow_symlinks) {
    std::string p(path);
    struct stat st{};
    int rc = follow_symlinks ? ::stat(p.c_str(), &st) : ::lstat(p.c_str(), &st);
    if (rc != 0) return StatInfo{};
    return stat_from_struct(st);
}

std::vector<std::uint8_t> read_file_secure_0600(std::string_view abs_path, std::size_t max_bytes) {
    if (abs_path.empty() || abs_path.front() != '/') {
        throw std::runtime_error("Key file path must be absolute");
    }
    std::string p(abs_path);
    int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) throw std::runtime_error("Failed to open secure key file: " + p);
    FileFd f(fd);
    auto st = f.fstat_info();
    if (!st.is_regular || (st.mode & 0077) != 0) {
        throw std::runtime_error("Secure key file must be a regular file with 0600/0400 permissions: " + p);
    }
    return f.read_all(max_bytes);
}

BlockingSocket::~BlockingSocket() { close(); }

BlockingSocket& BlockingSocket::operator=(BlockingSocket&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

void BlockingSocket::close() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

BlockingSocket BlockingSocket::connect_tcp(std::string_view host, std::uint16_t port, int timeout_ms) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    std::string h(host);
    std::string port_str = std::to_string(port);
    struct addrinfo* res = nullptr;
    if (::getaddrinfo(h.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        throw std::runtime_error("Failed to resolve TCP host: " + h);
    }

    int sock = -1;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        int fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        set_cloexec_nonblock(fd, true);
        configure_socket_common(fd);

        int rc = ::connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            sock = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd{fd, POLLOUT, 0};
            int pr = ::poll(&pfd, 1, timeout_ms);
            if (pr > 0) {
                int err = 0;
                socklen_t elen = sizeof(err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                    sock = fd;
                    break;
                }
            }
        }
        ::close(fd);
    }
    ::freeaddrinfo(res);

    if (sock < 0) {
        throw std::runtime_error(std::format("Failed to connect to {}:{}", host, port));
    }
    int fl = ::fcntl(sock, F_GETFL, 0);
    if (fl >= 0) ::fcntl(sock, F_SETFL, fl & ~O_NONBLOCK);
    BlockingSocket out(sock);
    out.set_timeout_ms(timeout_ms);
    return out;
}

BlockingSocket BlockingSocket::connect_unix(std::string_view socket_path, int timeout_ms) {
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socket_path.size() >= sizeof(addr.sun_path)) {
        throw std::runtime_error("Unix domain socket path too long");
    }
    std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) throw std::runtime_error("socket(AF_UNIX) failed");
    set_cloexec_nonblock(fd, false);
#if defined(SO_NOSIGPIPE)
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        throw std::runtime_error("Unix socket connect failed: " + std::string(socket_path));
    }
    BlockingSocket out(fd);
    out.set_timeout_ms(timeout_ms);
    return out;
}

void BlockingSocket::set_timeout_ms(int timeout_ms) {
    if (fd_ < 0) return;
    struct timeval tv{};
    if (timeout_ms > 0) {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
    }
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void BlockingSocket::write_all(std::span<const std::uint8_t> data) {
    std::size_t off = 0;
    while (off < data.size()) {
#if defined(MSG_NOSIGNAL)
        ssize_t n = ::send(fd_, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#else
        ssize_t n = ::send(fd_, data.data() + off, data.size() - off, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Socket send failed");
        }
        off += static_cast<std::size_t>(n);
    }
}

void BlockingSocket::writev_all(std::span<const std::span<const std::uint8_t>> buffers) {
    for (auto b : buffers) {
        if (!b.empty()) write_all(b);
    }
}

void BlockingSocket::read_exact(std::span<std::uint8_t> dst) {
    std::size_t off = 0;
    while (off < dst.size()) {
        ssize_t n = ::recv(fd_, dst.data() + off, dst.size() - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Socket recv failed or timed out");
        }
        if (n == 0) {
            throw std::runtime_error("Peer closed socket unexpectedly");
        }
        off += static_cast<std::size_t>(n);
    }
}

bool BlockingSocket::poll_readable(int timeout_ms) const {
    struct pollfd pfd{fd_, POLLIN, 0};
    int r = ::poll(&pfd, 1, timeout_ms);
    return r > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

EventPoller::EventPoller() {
    int pipefds[2]{-1, -1};
    if (::pipe(pipefds) != 0) throw std::runtime_error("pipe failed");
    wake_read_fd_ = pipefds[0];
    wake_write_fd_ = pipefds[1];
    set_cloexec_nonblock(wake_read_fd_, true);
    set_cloexec_nonblock(wake_write_fd_, true);

#if defined(__APPLE__)
    poll_fd_ = ::kqueue();
    if (poll_fd_ < 0) {
        ::close(wake_read_fd_);
        ::close(wake_write_fd_);
        throw std::runtime_error("kqueue failed");
    }
    set_cloexec_nonblock(poll_fd_, false);
    struct kevent kev{};
    EV_SET(&kev, wake_read_fd_, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
    ::kevent(poll_fd_, &kev, 1, nullptr, 0, nullptr);
#elif defined(__linux__)
    poll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (poll_fd_ < 0) {
        ::close(wake_read_fd_);
        ::close(wake_write_fd_);
        throw std::runtime_error("epoll_create1 failed");
    }
    struct epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = std::numeric_limits<std::uint64_t>::max();
    ::epoll_ctl(poll_fd_, EPOLL_CTL_ADD, wake_read_fd_, &ev);
#endif
}

EventPoller::~EventPoller() {
    if (poll_fd_ >= 0) ::close(poll_fd_);
    if (wake_read_fd_ >= 0) ::close(wake_read_fd_);
    if (wake_write_fd_ >= 0) ::close(wake_write_fd_);
}

void EventPoller::add_or_modify(int fd, std::uint64_t user_data, bool want_read, bool want_write) {
#if defined(__APPLE__)
    struct kevent changes[2]{};
    if (want_read) {
        EV_SET(&changes[0], fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, reinterpret_cast<void*>(user_data));
    } else {
        EV_SET(&changes[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    }
    if (want_write) {
        EV_SET(&changes[1], fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0, reinterpret_cast<void*>(user_data));
    } else {
        EV_SET(&changes[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    }
    ::kevent(poll_fd_, &changes[0], 1, nullptr, 0, nullptr);
    ::kevent(poll_fd_, &changes[1], 1, nullptr, 0, nullptr);
#elif defined(__linux__)
    struct epoll_event ev{};
    ev.events = (want_read ? EPOLLIN : 0) | (want_write ? EPOLLOUT : 0);
    ev.data.u64 = user_data;
    if (::epoll_ctl(poll_fd_, EPOLL_CTL_MOD, fd, &ev) != 0 && errno == ENOENT) {
        ::epoll_ctl(poll_fd_, EPOLL_CTL_ADD, fd, &ev);
    }
#endif
}

void EventPoller::remove(int fd) noexcept {
#if defined(__APPLE__)
    struct kevent changes[2]{};
    EV_SET(&changes[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    EV_SET(&changes[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    ::kevent(poll_fd_, &changes[0], 1, nullptr, 0, nullptr);
    ::kevent(poll_fd_, &changes[1], 1, nullptr, 0, nullptr);
#elif defined(__linux__)
    ::epoll_ctl(poll_fd_, EPOLL_CTL_DEL, fd, nullptr);
#endif
}

void EventPoller::wake() noexcept {
    std::uint8_t byte = 1;
    (void)::write(wake_write_fd_, &byte, 1);
}

std::size_t EventPoller::wait(std::span<Event> out_events, int timeout_ms) {
    if (out_events.empty()) return 0;
#if defined(__APPLE__)
    std::vector<struct kevent> kevs(out_events.size());
    struct timespec ts{};
    struct timespec* tsp = nullptr;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (timeout_ms % 1000) * 1'000'000L;
        tsp = &ts;
    }
    int n = ::kevent(poll_fd_, nullptr, 0, kevs.data(), static_cast<int>(kevs.size()), tsp);
    if (n <= 0) return 0;
    std::size_t count = 0;
    for (int i = 0; i < n; ++i) {
        int fd = static_cast<int>(kevs[static_cast<std::size_t>(i)].ident);
        if (fd == wake_read_fd_) {
            std::uint8_t drain[64];
            while (::read(wake_read_fd_, drain, sizeof(drain)) > 0) {}
            continue;
        }
        Event ev{};
        ev.fd = fd;
        ev.user_data = reinterpret_cast<std::uint64_t>(kevs[static_cast<std::size_t>(i)].udata);
        ev.readable = (kevs[static_cast<std::size_t>(i)].filter == EVFILT_READ);
        ev.writable = (kevs[static_cast<std::size_t>(i)].filter == EVFILT_WRITE);
        ev.hangup_or_error = (kevs[static_cast<std::size_t>(i)].flags & (EV_EOF | EV_ERROR)) != 0;
        out_events[count++] = ev;
    }
    return count;
#elif defined(__linux__)
    std::vector<struct epoll_event> evs(out_events.size());
    int n = ::epoll_wait(poll_fd_, evs.data(), static_cast<int>(evs.size()), timeout_ms);
    if (n <= 0) return 0;
    std::size_t count = 0;
    for (int i = 0; i < n; ++i) {
        if (evs[static_cast<std::size_t>(i)].data.u64 == std::numeric_limits<std::uint64_t>::max()) {
            std::uint8_t drain[64];
            while (::read(wake_read_fd_, drain, sizeof(drain)) > 0) {}
            continue;
        }
        Event ev{};
        ev.user_data = evs[static_cast<std::size_t>(i)].data.u64;
        ev.readable = (evs[static_cast<std::size_t>(i)].events & EPOLLIN) != 0;
        ev.writable = (evs[static_cast<std::size_t>(i)].events & EPOLLOUT) != 0;
        ev.hangup_or_error = (evs[static_cast<std::size_t>(i)].events & (EPOLLHUP | EPOLLERR)) != 0;
        out_events[count++] = ev;
    }
    return count;
#endif
}

int create_nonblocking_listener(std::string_view bind_host, std::uint16_t port, int backlog) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    std::string h(bind_host.empty() ? "127.0.0.1" : bind_host);
    std::string p = std::to_string(port);
    struct addrinfo* res = nullptr;
    if (::getaddrinfo(h.c_str(), p.c_str(), &hints, &res) != 0 || !res) {
        throw std::runtime_error("getaddrinfo failed for listener: " + h);
    }

    int listen_fd = -1;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        int fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        set_cloexec_nonblock(fd, true);
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (rp->ai_family == AF_INET6) {
            int v6only = (h == "::" || h == "[::]") ? 0 : 1;
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
        }
        if (::bind(fd, rp->ai_addr, rp->ai_addrlen) == 0 && ::listen(fd, backlog) == 0) {
            listen_fd = fd;
            break;
        }
        ::close(fd);
    }
    ::freeaddrinfo(res);
    if (listen_fd < 0) {
        throw std::runtime_error(std::format("Failed to bind/listen on {}:{}", h, port));
    }
    return listen_fd;
}

std::uint16_t socket_local_port(int fd) {
    struct sockaddr_storage ss{};
    socklen_t slen = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &slen) != 0) return 0;
    if (ss.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const struct sockaddr_in*>(&ss)->sin_port);
    }
    if (ss.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const struct sockaddr_in6*>(&ss)->sin6_port);
    }
    return 0;
}

std::optional<AcceptedClient> accept_nonblocking(int listener_fd) {
    struct sockaddr_storage ss{};
    socklen_t slen = sizeof(ss);
    int cfd = ::accept(listener_fd, reinterpret_cast<struct sockaddr*>(&ss), &slen);
    if (cfd < 0) return std::nullopt;
    set_cloexec_nonblock(cfd, true);
    configure_socket_common(cfd);

    AcceptedClient client{};
    client.fd = cfd;
    char ipbuf[INET6_ADDRSTRLEN]{};
    if (ss.ss_family == AF_INET) {
        const auto* a4 = reinterpret_cast<const struct sockaddr_in*>(&ss);
        ::inet_ntop(AF_INET, &a4->sin_addr, ipbuf, sizeof(ipbuf));
        client.remote_ip = ipbuf;
        client.remote_port = ntohs(a4->sin_port);
        std::uint32_t host_ip = ntohl(a4->sin_addr.s_addr);
        client.is_loopback = ((host_ip & 0xFF000000u) == 0x7F000000u);
    } else if (ss.ss_family == AF_INET6) {
        const auto* a6 = reinterpret_cast<const struct sockaddr_in6*>(&ss);
        ::inet_ntop(AF_INET6, &a6->sin6_addr, ipbuf, sizeof(ipbuf));
        client.remote_ip = ipbuf;
        client.remote_port = ntohs(a6->sin6_port);
        if (IN6_IS_ADDR_LOOPBACK(&a6->sin6_addr)) {
            client.is_loopback = true;
        } else if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
            std::uint32_t v4;
            std::memcpy(&v4, &a6->sin6_addr.s6_addr[12], 4);
            client.is_loopback = ((ntohl(v4) & 0xFF000000u) == 0x7F000000u);
        }
    }
    return client;
}

std::ptrdiff_t recv_nonblocking(int fd, std::span<std::uint8_t> buf, bool& would_block) noexcept {
    would_block = false;
    while (true) {
        ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n >= 0) return static_cast<std::ptrdiff_t>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            would_block = true;
            return 0;
        }
        return -1;
    }
}

std::ptrdiff_t writev_nonblocking(int fd, std::span<const IoSpan> spans, bool& would_block) noexcept {
    would_block = false;
    if (spans.empty()) return 0;
    std::array<struct iovec, 16> iov{};
    const std::size_t count = std::min<std::size_t>(spans.size(), iov.size());
    for (std::size_t i = 0; i < count; ++i) {
        iov[i].iov_base = const_cast<std::uint8_t*>(spans[i].data);
        iov[i].iov_len = spans[i].size;
    }
    while (true) {
        ssize_t n = ::writev(fd, iov.data(), static_cast<int>(count));
        if (n >= 0) return static_cast<std::ptrdiff_t>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            would_block = true;
            return 0;
        }
        return -1;
    }
}

std::ptrdiff_t sendfile_nonblocking(int sock_fd, int file_fd, std::uint64_t offset, std::size_t count, bool& would_block) noexcept {
    would_block = false;
    if (count == 0) return 0;
#if defined(__APPLE__)
    off_t len = static_cast<off_t>(count);
    while (true) {
        int rc = ::sendfile(file_fd, sock_fd, static_cast<off_t>(offset), &len, nullptr, 0);
        if (rc == 0) return static_cast<std::ptrdiff_t>(len);
        if (errno == EINTR) {
            if (len > 0) return static_cast<std::ptrdiff_t>(len);
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            would_block = true;
            return static_cast<std::ptrdiff_t>(len);
        }
        return -1;
    }
#elif defined(__linux__)
    off_t off = static_cast<off_t>(offset);
    while (true) {
        ssize_t sent = ::sendfile(sock_fd, file_fd, &off, count);
        if (sent >= 0) return static_cast<std::ptrdiff_t>(sent);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            would_block = true;
            return 0;
        }
        return -1;
    }
#endif
}

void close_fd(int fd) noexcept {
    if (fd >= 0) ::close(fd);
}

SubprocessResult run_subprocess(
    std::string_view executable,
    std::span<const std::string> args,
    std::span<const std::pair<std::string, std::string>> env,
    std::span<const std::uint8_t> stdin_bytes,
    int timeout_ms,
    std::size_t max_output_bytes) {
    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    int err_pipe[2]{-1, -1};
    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        if (in_pipe[0] >= 0) { ::close(in_pipe[0]); ::close(in_pipe[1]); }
        if (out_pipe[0] >= 0) { ::close(out_pipe[0]); ::close(out_pipe[1]); }
        if (err_pipe[0] >= 0) { ::close(err_pipe[0]); ::close(err_pipe[1]); }
        throw std::runtime_error("pipe creation failed for subprocess");
    }

    std::string exe(executable);
    std::vector<std::string> argv_store;
    argv_store.push_back(exe);
    for (const auto& a : args) argv_store.push_back(a);
    std::vector<char*> argv_ptrs;
    for (auto& s : argv_store) argv_ptrs.push_back(s.data());
    argv_ptrs.push_back(nullptr);

    std::vector<std::string> env_store;
    for (const auto& [k, v] : env) env_store.push_back(k + "=" + v);
    std::vector<char*> env_ptrs;
    for (auto& s : env_store) env_ptrs.push_back(s.data());
    env_ptrs.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        ::close(err_pipe[0]); ::close(err_pipe[1]);
        throw std::runtime_error("fork failed");
    }
    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        ::close(err_pipe[0]); ::close(err_pipe[1]);
        ::execve(exe.c_str(), argv_ptrs.data(), env_ptrs.data());
        _exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    set_cloexec_nonblock(in_pipe[1], true);
    set_cloexec_nonblock(out_pipe[0], true);
    set_cloexec_nonblock(err_pipe[0], true);

    SubprocessResult result{};
    std::size_t in_off = 0;
    if (stdin_bytes.empty()) {
        ::close(in_pipe[1]);
        in_pipe[1] = -1;
    }

    const std::int64_t deadline_ns = monotonic_ns() + static_cast<std::int64_t>(timeout_ms) * 1'000'000LL;
    std::uint8_t buf[8192];

    while (in_pipe[1] >= 0 || out_pipe[0] >= 0 || err_pipe[0] >= 0) {
        std::int64_t rem_ns = deadline_ns - monotonic_ns();
        if (rem_ns <= 0) {
            result.timed_out = true;
            ::kill(pid, SIGKILL);
            break;
        }
        int wait_ms = static_cast<int>(std::min<std::int64_t>(50, (rem_ns + 999'999LL) / 1'000'000LL));
        struct pollfd pfds[3]{};
        int nfds = 0;
        int in_idx = -1, out_idx = -1, err_idx = -1;
        if (in_pipe[1] >= 0) { in_idx = nfds; pfds[nfds++] = {in_pipe[1], POLLOUT, 0}; }
        if (out_pipe[0] >= 0) { out_idx = nfds; pfds[nfds++] = {out_pipe[0], POLLIN, 0}; }
        if (err_pipe[0] >= 0) { err_idx = nfds; pfds[nfds++] = {err_pipe[0], POLLIN, 0}; }

        int pr = ::poll(pfds, static_cast<nfds_t>(nfds), wait_ms);
        if (pr <= 0) continue;

        if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t w = ::write(in_pipe[1], stdin_bytes.data() + in_off, stdin_bytes.size() - in_off);
            if (w > 0) {
                in_off += static_cast<std::size_t>(w);
                if (in_off >= stdin_bytes.size()) {
                    ::close(in_pipe[1]);
                    in_pipe[1] = -1;
                }
            } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                ::close(in_pipe[1]);
                in_pipe[1] = -1;
            }
        }
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t r = ::read(out_pipe[0], buf, sizeof(buf));
            if (r > 0) {
                if (result.stdout_bytes.size() + static_cast<std::size_t>(r) > max_output_bytes) {
                    ::kill(pid, SIGKILL);
                    result.exit_code = -2;
                    break;
                }
                result.stdout_bytes.insert(result.stdout_bytes.end(), buf, buf + r);
            } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                ::close(out_pipe[0]);
                out_pipe[0] = -1;
            }
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t r = ::read(err_pipe[0], buf, sizeof(buf));
            if (r > 0) {
                if (result.stderr_bytes.size() + static_cast<std::size_t>(r) <= max_output_bytes) {
                    result.stderr_bytes.insert(result.stderr_bytes.end(), buf, buf + r);
                }
            } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                ::close(err_pipe[0]);
                err_pipe[0] = -1;
            }
        }
    }

    if (in_pipe[1] >= 0) ::close(in_pipe[1]);
    if (out_pipe[0] >= 0) ::close(out_pipe[0]);
    if (err_pipe[0] >= 0) ::close(err_pipe[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!result.timed_out && result.exit_code != -2) {
        result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    return result;
}

} // namespace fsus::sys
