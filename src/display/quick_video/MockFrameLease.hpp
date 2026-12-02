// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <variant>
#include <vector>

namespace aa::display::quick_video {

enum class Matrix { unspecified, bt601, bt709 };
enum class Range { unspecified, limited, full };
enum class ChromaSiting { centered, cosited };
enum class Transfer { sdr, pq, hlg };
enum class Primaries { bt601, bt709, bt2020 };

struct Plane {
    std::size_t offset;
    std::size_t pitch;
};

// The mock allocation is linear NV12 (8 bit), with one byte vector backing
// both planes. Its visible rectangle starts at the coded origin.
struct MockFrame {
    int width;
    int height;
    int visible_width;
    int visible_height;
    Plane y;
    Plane uv;
    std::vector<std::uint8_t> bytes;
    Matrix matrix{Matrix::unspecified};
    Range range{Range::unspecified};
    ChromaSiting siting{ChromaSiting::centered};
    Transfer transfer{Transfer::sdr};
    Primaries primaries{Primaries::bt709};
};

enum class LeaseError {
    invalid_layout, colour_unsupported, credits_exhausted, generation_faulted, probe_already_used, allocation_id_exhausted
};

// Test-owned observation and injection points. Fence numbers are local to
// this allocation. Advancing completed_pass covers that pass and all earlier
// passes. A failed insertion has no fence number the presenter can retire with.
// Each probe can be attached to one allocation over its lifetime.
struct MockFrameProbe {
    std::atomic<bool> auto_signal{true};
    std::atomic<bool> fail_next_fence{false};
    std::atomic<bool> fence_error{false};
    std::atomic<std::uint64_t> completed_pass{0};
    std::atomic<std::uint64_t> passes{0};
    std::atomic<unsigned> polls{0};
    std::atomic<unsigned> releases{0};
    std::atomic<unsigned> quarantines{0};

private:
    friend class MockPool;
    std::atomic<bool> claimed_{false};
};

class MockPool;

class MockFrameLease final {
public:
    MockFrameLease(MockFrameLease&& other) noexcept;
    MockFrameLease& operator=(MockFrameLease&&) = delete;
    ~MockFrameLease();

    const MockFrame& frame() const;
    void mark_submitted();
    void return_unused() &&;

    class PassFence {
    public:
        PassFence() = default;
        explicit operator bool() const { return pass_ != 0; }

    private:
        friend class MockFrameLease;
        friend class MockPool;
        PassFence(std::uint64_t allocation_id, std::uint64_t pass) : allocation_id_(allocation_id), pass_(pass) {}
        std::uint64_t allocation_id_{};
        std::uint64_t pass_{};
    };
    [[nodiscard]] PassFence fence_after_pass();
    void retire(PassFence fence) &&;

private:
    friend class MockPool;
    MockFrameLease(std::shared_ptr<MockPool> pool, std::size_t index);
    void relinquish(std::optional<PassFence> fence);

    std::shared_ptr<MockPool> pool_;
    std::size_t index_;
};

// One mock capture generation. The owner keeps the pool alive and polls it
// from its worker, including after the item detaches. No Qt thread polls.
class MockPool final : public std::enable_shared_from_this<MockPool> {
public:
    static std::shared_ptr<MockPool> create();

    std::variant<MockFrameLease, LeaseError> acquire(MockFrame frame, std::shared_ptr<MockFrameProbe> probe);
    void poll_retirements();
    [[nodiscard]] unsigned lease_dropped_unfenced() const { return dropped_unfenced_.load(); }

private:
    friend class MockFrameLease;
    MockPool() = default;

    enum class State { unused, submitted, retiring, quarantined };
    struct Allocation {
        MockFrame frame;
        std::shared_ptr<MockFrameProbe> probe;
        const std::uint64_t id;
        State state{State::unused};
        std::uint64_t latest_pass{};
        bool latest_fence_valid{};
        MockFrameLease::PassFence fence{};
    };

    void relinquish(std::size_t index, std::optional<MockFrameLease::PassFence> fence);
    void release(std::unique_ptr<Allocation>& slot);
    void quarantine(Allocation& allocation);

    std::mutex mutex_;
    std::array<std::unique_ptr<Allocation>, 3> slots_{};
    bool faulted_{};
    std::atomic<unsigned> dropped_unfenced_{0};
};

} // namespace aa::display::quick_video
