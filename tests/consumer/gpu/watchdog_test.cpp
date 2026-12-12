// SPDX-License-Identifier: GPL-3.0-or-later
// #297 F2: hung backend calls are bounded, by the independent call watchdog and
// by CapturePool's timed backend lock.
#include "GpuFakes.hpp"

#include <aa/consumer/gpu/CallWatchdog.hpp>
#include <aa/consumer/gpu/FrameLease.hpp>

#include <gtest/gtest.h>

#include <condition_variable>
#include <filesystem>
#include <future>
#include <optional>
#include <thread>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;

class Gate final {
public:
    void wait() {
        std::unique_lock lock{mutex_};
        entered_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return open_; });
    }
    bool entered() {
        std::unique_lock lock{mutex_};
        return changed_.wait_for(lock, 5s, [this] { return entered_; });
    }
    void release() {
        const std::lock_guard lock{mutex_};
        open_ = true;
        changed_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool entered_{};
    bool open_{};
};

class GatedBackend final : public PoolBackend {
public:
    explicit GatedBackend(Gate& gate) : gate_(gate) {}
    void requeue(std::uint32_t) override {
        ++requeues;
        gate_.wait();
    }
    void close_fd(int) override { ++closes; }
    std::atomic<unsigned> requeues{};
    std::atomic<unsigned> closes{};

private:
    Gate& gate_;
};

TEST(CallWatchdog, ReportsOneStallForACallPastItsLimit) {
    std::promise<std::string> stalled;
    std::atomic<unsigned> reports{};
    CallWatchdog watchdog{[&](const std::string& call) {
                              if (reports.fetch_add(1) == 0) {
                                  stalled.set_value(call);
                              }
                          },
                          50ms};
    {
        const CallWatchdog::Scope quick{watchdog, "quick"};
    }
    const auto started = std::chrono::steady_clock::now();
    {
        const CallWatchdog::Scope outer{watchdog, "stuck"};
        const CallWatchdog::Scope nested{watchdog, "nested"};
        auto future = stalled.get_future();
        ASSERT_EQ(future.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(future.get(), "stuck");
        EXPECT_GE(std::chrono::steady_clock::now() - started, 50ms);
        std::this_thread::sleep_for(100ms);
    }
    EXPECT_TRUE(watchdog.stalled());
    EXPECT_EQ(reports.load(), 1U);
}

TEST(CallWatchdog, ShortCallsNeverStall) {
    std::atomic<unsigned> reports{};
    CallWatchdog watchdog{[&](const std::string&) { ++reports; }, 200ms};
    for (int i = 0; i < 100; ++i) {
        const CallWatchdog::Scope scope{watchdog, "call"};
    }
    std::this_thread::sleep_for(300ms); // idle time is not a call
    EXPECT_EQ(reports.load(), 0U);
}

struct GatedPool {
    Gate gate;
    std::shared_ptr<GatedBackend> backend = std::make_shared<GatedBackend>(gate);
    std::shared_ptr<test::FakeFences> fences = std::make_shared<test::FakeFences>();
    std::shared_ptr<CapturePool> pool;
    GatedPool() {
        auto entry = test::test_entry();
        entry.progress_reserve = 0;
        auto check = check_pool(*derive_layout(entry, 1920, 1088), test::test_pool(5));
        CapturePool::Dependencies dependencies;
        dependencies.backend = backend;
        dependencies.fences = fences;
        CapturePoolConfig config{1, 2};
        config.backend_wait = 100ms;
        pool = CapturePool::create(config, check.buffers, std::move(dependencies));
    }
    FrameLease acquire(std::uint32_t index) {
        auto result = pool->acquire(FrameIdentity{1, 2, index, 1, 1, 1}, ResolvedColour{});
        return std::move(std::get<FrameLease>(result));
    }
};

std::size_t thread_count() {
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator{"/proc/self/task"}) {
        ++count;
    }
    return count;
}

// Runs `call` on its own thread. Returns how long the call itself took, or
// nothing if it did not return within `outer`; then the gate is opened, so a
// regression fails the test instead of hanging the suite. `outer` is generous
// (thread start-up and CI load); callers check the call's own time tightly.
template <typename Call>
std::optional<std::chrono::steady_clock::duration> call_time(Gate& gate, std::chrono::milliseconds outer,
                                                             Call call) {
    auto future = std::async(std::launch::async, [call = std::move(call)]() mutable {
        const auto started = std::chrono::steady_clock::now();
        call();
        return std::chrono::steady_clock::now() - started;
    });
    if (future.wait_for(outer) == std::future_status::ready) {
        return future.get();
    }
    gate.release();
    future.get();
    return std::nullopt;
}

// The decode owner's thread, stuck in a gated backend call. Every exit path,
// an early ASSERT included, opens the gate and joins it: a still-joinable
// std::thread would abort the process instead of failing the test.
class GatedOwner final {
public:
    template <typename Call>
    GatedOwner(Gate& gate, Call call) : gate_(gate), thread_(std::move(call)) {}
    ~GatedOwner() { finish(); }
    GatedOwner(const GatedOwner&) = delete;
    GatedOwner& operator=(const GatedOwner&) = delete;
    void finish() {
        gate_.release();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    Gate& gate_;
    std::thread thread_;
};

// The F2 scenario: a stuck QBUF while the pool returns a buffer.
TEST(BoundedBackendCalls, ShutdownAndPollNeverWaitPastAStuckRequeue) {
    const std::size_t threads_before = thread_count();
    GatedPool fixture;
    {
        FrameLease lease = fixture.acquire(0);
        std::move(lease).return_unused();
    }
    GatedOwner owner{fixture.gate, [&] { fixture.pool->poll(); }}; // issues the QBUF, which hangs
    ASSERT_TRUE(fixture.gate.entered());

    const auto polled = call_time(fixture.gate, 2s, [&] { fixture.pool->poll(); });
    ASSERT_TRUE(polled) << "poll blocked behind the stuck QBUF";
    EXPECT_LT(*polled, 100ms) << "poll waited for the stuck QBUF";

    CapturePool::Teardown teardown{CapturePool::Teardown::pending};
    const auto waited = call_time(fixture.gate, 5s, [&] { teardown = fixture.pool->shutdown(Clock::now() + 200ms); });
    ASSERT_TRUE(waited) << "shutdown waited past its deadline behind the stuck QBUF";
    EXPECT_EQ(teardown, CapturePool::Teardown::restart_required);
    EXPECT_GE(*waited, 150ms);
    EXPECT_LT(*waited, 2s);
    EXPECT_EQ(fixture.backend->closes.load(), 0U); // nothing reclaimed under a call in flight
    owner.finish(); // the gate stays closed until here on the success path
    EXPECT_EQ(fixture.backend->requeues.load(), 1U);
    // No thread outlives the episode. A joined thread can stay listed in
    // /proc/self/task for a moment until the kernel reaps it; a leaked one never goes.
    const auto reaped_by = std::chrono::steady_clock::now() + 2s;
    while (thread_count() > threads_before && std::chrono::steady_clock::now() < reaped_by) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_LE(thread_count(), threads_before); // an earlier test's thread may still be reaping at the baseline
}

TEST(BoundedBackendCalls, AcquireFaultsInsteadOfWaitingForever) {
    GatedPool fixture;
    FrameLease first = fixture.acquire(0);
    std::move(first).return_unused();
    GatedOwner owner{fixture.gate, [&] { fixture.pool->poll(); }};
    ASSERT_TRUE(fixture.gate.entered());
    const auto started = std::chrono::steady_clock::now();
    const auto result = fixture.pool->acquire(FrameIdentity{1, 2, 1, 2, 2, 2}, ResolvedColour{});
    EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
    ASSERT_TRUE(std::holds_alternative<Refusal>(result));
    EXPECT_EQ(std::get<Refusal>(result).cause, "backend_call_blocked");
    EXPECT_EQ(fixture.pool->owner_of(1), BufferOwner::idle);
    ASSERT_TRUE(fixture.pool->fault());
    owner.finish(); // the gate stays closed until here on the success path
    EXPECT_EQ(fixture.backend->requeues.load(), 1U); // nothing after the fault
}

} // namespace
} // namespace aa::consumer::gpu
