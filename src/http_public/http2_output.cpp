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
    // Match the OS wrapper's iovec bound. Frames remain ordered on the
    // wire, even when one syscall ends halfway through a later frame.
    std::array<sys::IoSpan, 16> spans;
    std::size_t offered = 0;
    std::size_t count = 0;
    const auto payload = [](const Frame& frame) {
        return frame.owner ? frame.data : std::span<const std::uint8_t>(frame.copied);
    };
    for (const auto& frame : frames_) {
        const auto header_skip = std::min(frame.sent, FrameHeaderSize);
        const auto header = std::span(frame.header).subspan(header_skip);
        const auto rest = payload(frame).subspan(frame.sent - header_skip);
        const auto needed = static_cast<std::size_t>(!header.empty()) + static_cast<std::size_t>(!rest.empty());
        if (needed > spans.size() - count) break;
        if (!header.empty()) spans[count++] = {header.data(), header.size()};
        if (!rest.empty()) spans[count++] = {rest.data(), rest.size()};
        offered += header.size() + rest.size();
    }
    bool blocked = false;
    const auto n = writer(std::span(spans).first(count), blocked);
    if (n <= 0) return blocked ? WriteResult::Blocked : WriteResult::Failed;
    auto written = static_cast<std::size_t>(n);
    if (written > offered) return WriteResult::Failed;
    while (written != 0) {
        auto& frame = frames_.front();
        const auto size = FrameHeaderSize + payload(frame).size();
        const auto advance = std::min(written, size - frame.sent);
        frame.sent += advance;
        written -= advance;
        if (frame.sent != size) break;

        // Charge complete queued frames until their buffers are released.
        wire_ -= size;
        if (frame.owner) {
            auto it = owners_.find(frame.owner.get());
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
