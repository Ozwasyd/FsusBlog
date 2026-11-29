module fsus.http2.output;

import std;
import fsus.http;
import fsus.http2.connection;
import fsus.http2.frames;
import fsus.sys;

namespace fsus::http2 {

bool OutputQueue::can_accept() const noexcept {
    // One input can produce one bounded header block plus small control frames.
    return FrameCap - frames_.size() >= 8 && WireCap - wire_ >= 64 * 1024;
}

bool OutputQueue::can_pump() const noexcept {
    return FrameCap - frames_.size() >= Connection::StreamCap &&
           WireCap - wire_ >= Connection::StreamCap * (DefaultMaxFramePayload + FrameHeaderSize) &&
           OwnerCap - owned_ >= Connection::BufferedBodyCap;
}

bool OutputQueue::push(std::span<const std::uint8_t> header,
                       std::span<const std::uint8_t> payload, const Connection::Owner& owner) {
    if (header.size() != FrameHeaderSize || frames_.size() == FrameCap ||
        WireCap - wire_ < header.size() || payload.size() > WireCap - wire_ - header.size()) return false;
    const auto charge = owner ? std::max(owner->shared_body.size(), owner->owned_body.capacity()) : 0;
    const auto id = owner.get();
    if (id && !owners_.contains(id) && charge > OwnerCap - owned_) return false;

    Frame frame;
    std::ranges::copy(header, frame.header.begin());
    if (owner) {
        frame.owner = owner;
        frame.data = payload;
    } else if (!payload.empty()) {
        frame.copied.assign(payload.begin(), payload.end());
    }
    frames_.push_back(std::move(frame));
    if (id) {
        try {
            auto [it, added] = owners_.try_emplace(id, Charge{0, charge});
            if (added) owned_ += charge;
            ++it->second.frames;
        } catch (...) {
            frames_.pop_back();
            throw;
        }
    }
    wire_ += header.size() + payload.size();
    return true;
}

WriteResult OutputQueue::flush(const Write& writer) {
    if (frames_.empty()) return WriteResult::Empty;
    auto& f = frames_.front();
    const auto bytes = f.owner ? f.data : std::span<const std::uint8_t>(f.copied);
    const auto header_skip = std::min(f.sent, FrameHeaderSize);
    const auto payload_skip = f.sent - header_skip;
    const auto header = std::span(f.header).subspan(header_skip);
    const auto rest = bytes.subspan(payload_skip);
    std::array<sys::IoSpan, 2> spans{};
    std::size_t count = 0;
    if (!header.empty()) spans[count++] = {header.data(), header.size()};
    if (!rest.empty()) spans[count++] = {rest.data(), rest.size()};
    bool blocked = false;
    const auto n = writer(std::span(spans).first(count), blocked);
    if (n <= 0) return blocked ? WriteResult::Blocked : WriteResult::Failed;
    if (static_cast<std::size_t>(n) > header.size() + rest.size()) return WriteResult::Failed;
    f.sent += static_cast<std::size_t>(n);
    // Charge complete queued frames until their buffers are released.
    if (f.sent == FrameHeaderSize + bytes.size()) {
        wire_ -= f.sent;
        if (f.owner) {
            auto it = owners_.find(f.owner.get());
            if (--it->second.frames == 0) {
                owned_ -= it->second.bytes;
                owners_.erase(it);
            }
        }
        frames_.pop_front();
    }
    return WriteResult::Progress;
}

} // namespace fsus::http2
