module fsus.http2.output;

import std;
import fsus.http.types;
import fsus.http2.connection;
import fsus.http2.frames;
import fsus.sys;

namespace fsus::http2 {

bool OutputQueue::can_accept() const noexcept {
    // One input can produce one bounded header block plus small control frames.
    return FrameCap - count_ >= 8 && WireCap - wire_ >= 64 * 1024;
}

std::size_t OutputQueue::pump_frame_budget(std::size_t max_frame_payload) const noexcept {
    const std::size_t max_data_wire = std::max<std::size_t>(1, max_frame_payload) + FrameHeaderSize;
    if (owned_ >= OwnerCap && owners_.size() > 1) return 0;
    const std::size_t frame_room = FrameCap - count_;
    const std::size_t wire_room = (WireCap - wire_) / max_data_wire;
    return std::min<std::size_t>({frame_room, wire_room, 16});
}

bool OutputQueue::can_pump(std::size_t max_frame_payload) const noexcept {
    return pump_frame_budget(max_frame_payload) > 0;
}

void OutputQueue::grow_ring() {
    const std::size_t next_cap = std::min<std::size_t>(cap_ * 2, FrameCap);
    auto next = std::make_unique<Frame[]>(next_cap);
    Frame* old = ring_data();
    const std::size_t mask = cap_ - 1;
    for (std::size_t i = 0; i < count_; ++i) {
        next[i] = std::move(old[(head_ + i) & mask]);
    }
    heap_ring_ = std::move(next);
    cap_ = next_cap;
    head_ = 0;
}

bool OutputQueue::push(std::span<const std::uint8_t> header,
                       std::span<const std::uint8_t> payload, const Connection::Owner& owner) {
    if (header.size() != FrameHeaderSize || count_ == FrameCap ||
        WireCap - wire_ < header.size() || payload.size() > WireCap - wire_ - header.size()) return false;
    // Grow ring before touching owners_ so the final ring insertion is strictly noexcept (zero try/catch!).
    if (count_ == cap_) [[unlikely]] {
        grow_ring();
    }
    Frame frame;
    std::memcpy(frame.prefix.data(), header.data(), FrameHeaderSize);
    Frame* ring = ring_data();
    const std::size_t mask = cap_ - 1;
    if (owner) {
        frame.data = payload;
        const auto id = owner.get();
        if (count_ > 0) {
            auto& back = ring[(head_ + count_ - 1) & mask];
            if (back.charge && back.charge->owner.get() == id) {
                frame.charge = back.charge;
            }
        }
        if (!frame.charge) {
            if (auto it = owners_.find(id); it != owners_.end()) {
                frame.charge = &it->second;
            } else {
                // Shared immutable snapshot buffers do not add per-connection heap cost.
                const auto charge = owner->shared_body.empty() ? owner->owned_body.capacity() : 0;
                // Allow one oversize owned response (e.g. bulk export ZIP) when alone in the queue.
                if (charge > 0 && owned_ != 0 && (owned_ >= OwnerCap || charge > OwnerCap - owned_)) return false;
                auto added = owners_.try_emplace(id, Charge{owner, 0, charge}).first;
                frame.charge = &added->second;
            }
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
    auto& slot = ring[(head_ + count_) & mask];
    slot = std::move(frame);
    ++count_;
    if (auto* charge = slot.charge) {
        if (charge->frames++ == 0) owned_ += charge->bytes;
    }
    wire_ += header.size() + payload.size();
    return true;
}

namespace {

template <typename WriteFn>
WriteResult flush_impl(
    auto* ring, std::size_t cap, std::size_t& head, std::size_t& count,
    std::size_t& wire, std::size_t& owned, auto& owners, WriteFn&& write_fn) {
    if (count == 0) return WriteResult::Empty;
    // Match the OS wrapper's iovec bound. Frames remain ordered on the
    // wire, even when one syscall ends halfway through a later frame.
    std::array<sys::IoSpan, 16> spans;
    std::size_t offered = 0;
    std::size_t span_count = 0;
    const std::size_t mask = cap - 1;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& frame = ring[(head + i) & mask];
        const auto prefix_skip = std::min<std::size_t>(frame.sent, frame.prefix_size);
        const auto prefix = std::span(frame.prefix).first(frame.prefix_size).subspan(prefix_skip);
        const auto rest = frame.data.subspan(frame.sent - prefix_skip);
        const auto needed = static_cast<std::size_t>(!prefix.empty()) + static_cast<std::size_t>(!rest.empty());
        if (needed > spans.size() - span_count) break;
        if (!prefix.empty()) spans[span_count++] = {prefix.data(), prefix.size()};
        if (!rest.empty()) spans[span_count++] = {rest.data(), rest.size()};
        offered += prefix.size() + rest.size();
    }
    bool blocked = false;
    const auto n = write_fn(std::span<const sys::IoSpan>(spans.data(), span_count), blocked);
    if (n <= 0) return blocked ? WriteResult::Blocked : WriteResult::Failed;
    auto written = static_cast<std::size_t>(n);
    if (written > offered) return WriteResult::Failed;
    while (written != 0) {
        auto& frame = ring[head];
        const auto size = frame.prefix_size + frame.data.size();
        const auto advance = std::min(written, size - frame.sent);
        frame.sent += advance;
        written -= advance;
        if (frame.sent != size) break;

        // Charge complete queued frames until their buffers are released.
        wire -= size;
        if (auto* charge = frame.charge; charge && --charge->frames == 0) {
            owned -= charge->bytes;
            owners.erase(charge->owner.get());
        }
        frame.copied.reset();
        frame.data = {};
        frame.charge = nullptr;
        frame.sent = 0;
        frame.prefix_size = FrameHeaderSize;
        head = (head + 1) & mask;
        --count;
    }
    if (count == 0) head = 0;
    return WriteResult::Progress;
}

} // namespace

WriteResult OutputQueue::flush(const Write& writer) {
    return flush_impl(ring_data(), cap_, head_, count_, wire_, owned_, owners_, writer);
}

WriteResult OutputQueue::flush_fd(int fd) noexcept {
    return flush_impl(ring_data(), cap_, head_, count_, wire_, owned_, owners_,
                      [fd](std::span<const sys::IoSpan> spans, bool& blocked) noexcept {
                          return sys::writev_nonblocking(fd, spans, blocked);
                      });
}

} // namespace fsus::http2
