module fsus.http2.output;

import std;
import fsus.types;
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
    return std::min<std::size_t>({frame_room, wire_room, 32});
}

bool OutputQueue::can_pump(std::size_t max_frame_payload) const noexcept {
    return pump_frame_budget(max_frame_payload) > 0;
}

void OutputQueue::reset_for_reuse() noexcept {
    Frame* ring = ring_data();
    const std::size_t mask = cap_ - 1;
    for (std::size_t i = 0; i < count_; ++i) {
        auto& f = ring[(head_ + i) & mask];
        f.copied.reset();
        f.pin.reset();
        f.data = {};
        f.charge = nullptr;
        f.slab_consume = 0;
        f.sent = 0;
        f.prefix_size = FrameHeaderSize;
    }
    owners_.clear();
    slab_head_ = 0;
    slab_tail_ = 0;
    slab_used_ = 0;
    head_ = 0;
    count_ = 0;
    wire_ = 0;
    owned_ = 0;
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
    Frame* ring = ring_data();
    const std::size_t mask = cap_ - 1;
    if (owner) {
        std::memcpy(frame.prefix.data(), header.data(), FrameHeaderSize);
        frame.data = payload;
        // Shared immutable snapshot buffers & file chunks have zero owned-body heap charge:
        // pin directly on the Frame and bypass owners_ hash-map lookup/allocation/erase completely!
        const auto charge = owner->shared_body.empty() ? owner->owned_body.capacity() : 0;
        if (charge == 0) [[likely]] {
            frame.pin = owner;
        } else {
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
                    // Allow one oversize owned response (e.g. bulk export ZIP) when alone in the queue.
                    if (owned_ != 0 && (owned_ >= OwnerCap || charge > OwnerCap - owned_)) return false;
                    auto added = owners_.try_emplace(id, Charge{owner, 0, charge}).first;
                    frame.charge = &added->second;
                }
            }
        }
    } else if (!payload.empty()) {
        if (payload.size() <= InlinePayload) {
            std::memcpy(frame.prefix.data(), header.data(), FrameHeaderSize);
            std::memcpy(frame.prefix.data() + FrameHeaderSize, payload.data(), payload.size());
            frame.prefix_size = static_cast<std::uint8_t>(FrameHeaderSize + payload.size());
        } else {
            const std::size_t plen = payload.size();
            const std::size_t total = FrameHeaderSize + plen;
            bool placed_in_slab = false;
            if (plen <= CopySlabMaxEntry) [[likely]] {
                if (!copy_slab_) [[unlikely]] {
                    copy_slab_ = std::make_unique_for_overwrite<std::uint8_t[]>(CopySlabCap);
                }
                if (slab_used_ == 0) {
                    slab_head_ = 0;
                    slab_tail_ = 0;
                }
                if (slab_used_ < CopySlabCap) {
                    // Pack 9-byte HTTP/2 frame header + payload contiguously in copy_slab_ so consecutive
                    // HEADERS + DATA frames coalesce into ONE single writev / PQ-TLS IoSpan!
                    if (slab_tail_ >= slab_head_) {
                        const std::size_t tail_room = CopySlabCap - slab_tail_;
                        if (total <= tail_room) {
                            std::uint8_t* dst = copy_slab_.get() + slab_tail_;
                            std::memcpy(dst, header.data(), FrameHeaderSize);
                            std::memcpy(dst + FrameHeaderSize, payload.data(), plen);
                            slab_tail_ = (slab_tail_ + total) & (CopySlabCap - 1);
                            slab_used_ += total;
                            frame.prefix_size = 0;
                            frame.slab_consume = static_cast<std::uint32_t>(total);
                            frame.data = {dst, total};
                            placed_in_slab = true;
                        } else if (total <= slab_head_) {
                            // Wrap contiguously to offset 0; include tail_room pad in slab_consume.
                            std::uint8_t* dst = copy_slab_.get();
                            std::memcpy(dst, header.data(), FrameHeaderSize);
                            std::memcpy(dst + FrameHeaderSize, payload.data(), plen);
                            slab_tail_ = total;
                            slab_used_ += tail_room + total;
                            frame.prefix_size = 0;
                            frame.slab_consume = static_cast<std::uint32_t>(tail_room + total);
                            frame.data = {dst, total};
                            placed_in_slab = true;
                        }
                    } else if (total <= slab_head_ - slab_tail_) {
                        std::uint8_t* dst = copy_slab_.get() + slab_tail_;
                        std::memcpy(dst, header.data(), FrameHeaderSize);
                        std::memcpy(dst + FrameHeaderSize, payload.data(), plen);
                        slab_tail_ += total;
                        slab_used_ += total;
                        frame.prefix_size = 0;
                        frame.slab_consume = static_cast<std::uint32_t>(total);
                        frame.data = {dst, total};
                        placed_in_slab = true;
                    }
                }
            }
            if (!placed_in_slab) [[unlikely]] {
                std::memcpy(frame.prefix.data(), header.data(), FrameHeaderSize);
                frame.copied = std::make_unique_for_overwrite<std::uint8_t[]>(plen);
                std::memcpy(frame.copied.get(), payload.data(), plen);
                frame.data = {frame.copied.get(), plen};
            }
        }
    } else {
        std::memcpy(frame.prefix.data(), header.data(), FrameHeaderSize);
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

template <std::size_t MaxSpans, typename WriteFn>
WriteResult flush_impl(
    auto* ring, std::size_t cap, std::size_t& head, std::size_t& count,
    std::size_t& wire, std::size_t& owned, auto& owners,
    std::size_t& slab_head, std::size_t& slab_tail, std::size_t& slab_used,
    std::size_t slab_cap, WriteFn&& write_fn) {
    if (count == 0) return WriteResult::Empty;
    // Frames remain ordered on the wire even when one write ends halfway through a later frame.
    std::array<sys::IoSpan, MaxSpans> spans;
    std::size_t offered = 0;
    std::size_t span_count = 0;
    const std::size_t mask = cap - 1;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& frame = ring[(head + i) & mask];
        const auto prefix_skip = std::min<std::size_t>(frame.sent, frame.prefix_size);
        const auto prefix = std::span(frame.prefix).first(frame.prefix_size).subspan(prefix_skip);
        const auto rest = frame.data.subspan(frame.sent - prefix_skip);
        const bool rest_coalesces =
            !rest.empty() && prefix.empty() && span_count > 0 &&
            spans[span_count - 1].data + spans[span_count - 1].size == rest.data();
        const auto needed = static_cast<std::size_t>(!prefix.empty()) +
                            static_cast<std::size_t>(!rest.empty() && !rest_coalesces);
        if (needed > spans.size() - span_count) break;
        if (!prefix.empty()) spans[span_count++] = {prefix.data(), prefix.size()};
        if (rest_coalesces) {
            spans[span_count - 1].size += rest.size();
        } else if (!rest.empty()) {
            spans[span_count++] = {rest.data(), rest.size()};
        }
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
        if (frame.slab_consume != 0) {
            slab_head = (slab_head + frame.slab_consume) & (slab_cap - 1);
            slab_used -= frame.slab_consume;
            frame.slab_consume = 0;
            if (slab_used == 0) {
                slab_head = 0;
                slab_tail = 0;
            }
        }
        frame.copied.reset();
        frame.pin.reset();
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

WriteResult OutputQueue::flush(WriteRef writer) {
    return flush_impl<16>(ring_data(), cap_, head_, count_, wire_, owned_, owners_,
                          slab_head_, slab_tail_, slab_used_, CopySlabCap, writer);
}

WriteResult OutputQueue::flush_wide(WriteRef writer) {
    return flush_impl<64>(ring_data(), cap_, head_, count_, wire_, owned_, owners_,
                          slab_head_, slab_tail_, slab_used_, CopySlabCap, writer);
}

WriteResult OutputQueue::flush_fd(int fd) noexcept {
    return flush_impl<64>(ring_data(), cap_, head_, count_, wire_, owned_, owners_,
                          slab_head_, slab_tail_, slab_used_, CopySlabCap,
                          [fd](std::span<const sys::IoSpan> spans, bool& blocked) noexcept {
                              return sys::writev_nonblocking(fd, spans, blocked);
                          });
}

} // namespace fsus::http2
