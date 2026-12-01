module fsus.http2.output;

import std;
import fsus.http.types;
import fsus.http2.connection;
import fsus.http2.frames;
import fsus.sys;

namespace fsus::http2 {

bool OutputQueue::can_accept() const noexcept {
    // One input can produce one bounded header block plus small control frames.
    return FrameCap - frames_.size() >= 8 && WireCap - wire_ >= 64 * 1024;
}

std::size_t OutputQueue::pump_frame_budget(std::size_t max_frame_payload) const noexcept {
    const std::size_t max_data_wire = std::max<std::size_t>(1, max_frame_payload) + FrameHeaderSize;
    if (owned_ >= OwnerCap && owners_.size() > 1) return 0;
    const std::size_t frame_room = FrameCap - frames_.size();
    const std::size_t wire_room = (WireCap - wire_) / max_data_wire;
    return std::min<std::size_t>({frame_room, wire_room, 16});
}

bool OutputQueue::can_pump(std::size_t max_frame_payload) const noexcept {
    return pump_frame_budget(max_frame_payload) > 0;
}

bool OutputQueue::push(std::span<const std::uint8_t> header,
                       std::span<const std::uint8_t> payload, const Connection::Owner& owner) {
    if (header.size() != FrameHeaderSize || frames_.size() == FrameCap ||
        WireCap - wire_ < header.size() || payload.size() > WireCap - wire_ - header.size()) return false;
    Frame frame;
    std::memcpy(frame.prefix.data(), header.data(), FrameHeaderSize);
    auto added = owners_.end();
    if (owner) {
        frame.data = payload;
        const auto id = owner.get();
        if (!frames_.empty() && frames_.back().charge && frames_.back().charge->owner.get() == id) {
            frame.charge = frames_.back().charge;
        } else if (auto it = owners_.find(id); it != owners_.end()) {
            frame.charge = &it->second;
        } else {
            // Shared immutable snapshot buffers do not add per-connection heap cost.
            const auto charge = owner->shared_body.empty() ? owner->owned_body.capacity() : 0;
            // Allow one oversize owned response (e.g. bulk export ZIP) when alone in the queue.
            if (charge > 0 && owned_ != 0 && (owned_ >= OwnerCap || charge > OwnerCap - owned_)) return false;
            added = owners_.try_emplace(id, Charge{owner, 0, charge}).first;
            frame.charge = &added->second;
        }
    } else if (!payload.empty()) {
        if (payload.size() <= InlinePayload) {
            std::memcpy(frame.prefix.data() + FrameHeaderSize, payload.data(), payload.size());
            frame.prefix_size = static_cast<std::uint8_t>(FrameHeaderSize + payload.size());
        } else {
            frame.copied = std::make_unique_for_overwrite<std::uint8_t[]>(payload.size());
            std::memcpy(frame.copied.get(), payload.data(), payload.size());
            frame.data = {frame.copied.get(), payload.size()};
        }
    }
    try {
        frames_.push_back(std::move(frame));
    } catch (...) {
        if (added != owners_.end()) owners_.erase(added);
        throw;
    }
    if (auto* charge = frames_.back().charge) {
        if (charge->frames++ == 0) owned_ += charge->bytes;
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
    for (const auto& frame : frames_) {
        const auto prefix_skip = std::min<std::size_t>(frame.sent, frame.prefix_size);
        const auto prefix = std::span(frame.prefix).first(frame.prefix_size).subspan(prefix_skip);
        const auto rest = frame.data.subspan(frame.sent - prefix_skip);
        const auto needed = static_cast<std::size_t>(!prefix.empty()) + static_cast<std::size_t>(!rest.empty());
        if (needed > spans.size() - count) break;
        if (!prefix.empty()) spans[count++] = {prefix.data(), prefix.size()};
        if (!rest.empty()) spans[count++] = {rest.data(), rest.size()};
        offered += prefix.size() + rest.size();
    }
    bool blocked = false;
    const auto n = writer(std::span(spans).first(count), blocked);
    if (n <= 0) return blocked ? WriteResult::Blocked : WriteResult::Failed;
    auto written = static_cast<std::size_t>(n);
    if (written > offered) return WriteResult::Failed;
    while (written != 0) {
        auto& frame = frames_.front();
        const auto size = frame.prefix_size + frame.data.size();
        const auto advance = std::min(written, size - frame.sent);
        frame.sent += advance;
        written -= advance;
        if (frame.sent != size) break;

        // Charge complete queued frames until their buffers are released.
        wire_ -= size;
        if (auto* charge = frame.charge; charge && --charge->frames == 0) {
            owned_ -= charge->bytes;
            owners_.erase(charge->owner.get());
        }
        frames_.pop_front();
    }
    return WriteResult::Progress;
}

} // namespace fsus::http2
