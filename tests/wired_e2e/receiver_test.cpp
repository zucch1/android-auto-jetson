// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the actual harness adapters, not copies of their logging logic.
#include <chrono>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <future>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
// This state is private to the actual-main test inclusion. No callback registry
// lock is involved, and lock() never waits on the real mutex with state held.
struct ShutdownObservation {
    using Clock = std::chrono::steady_clock;
    struct Event {
        std::string name;
        std::thread::id thread;
    };
    std::mutex state;
    std::condition_variable cv;
    std::vector<Event> trace;
    std::thread::id owner;
    std::thread::id dispatcher;
    std::thread::id reset_owner;
    Clock::time_point published_at{};
    bool published = false;
    bool receive_held = false;
    bool release_receive = false;
    bool release_main = false;
    bool cleanup_held = false;
    bool release_cleanup = false;
    bool main_attempt = false;
    bool unprotected_stop = false;
    bool unprotected_during_cleanup = false;
    bool stop_owned = false;
    bool join_owned = false;
    bool reset_ok = false;
    bool gate_failed = false;
    bool closed = false;
    int resets = 0;
    int stops = 0;
    int joins = 0;
    int pings = 0;
    int replies = 0;
    int final_receives = 0;
    int post_close_io = 0;

    void record(const char *name) {
        trace.push_back({name, std::this_thread::get_id()});
        cv.notify_all();
    }
    void release_all() {
        release_receive = release_main = release_cleanup = true;
        cv.notify_all();
    }
    template <class Predicate>
    bool wait(std::unique_lock<std::mutex> &lock, Predicate predicate) {
        if (cv.wait_for(lock, std::chrono::seconds{2}, predicate)) {
            return true;
        }
        gate_failed = true;
        release_all();
        return false;
    }
    void published_false() {
        std::unique_lock lock(state);
        dispatcher = std::this_thread::get_id();
        published_at = Clock::now();
        published = true;
        record("false");
        (void)wait(lock, [&] { return release_main; });
    }
    void main_stop() {
        std::unique_lock lock(state);
        ++stops;
        stop_owned = owner == std::this_thread::get_id();
        if (!stop_owned) {
            unprotected_stop = true;
            unprotected_during_cleanup = cleanup_held && owner == reset_owner;
            record("MAIN_STOP_WITHOUT_SESSION_MUTEX");
            // The mutant proves the invariant violation, never a data race.
            // Release all gates on failure; do not access the source until reset.
            if (!wait(lock, [&] { return resets == 1; }) &&
                !wait(lock, [&] { return resets == 1; })) {
                std::abort();
            }
        }
        record("stop");
    }
    void main_join() {
        const std::lock_guard lock(state);
        ++joins;
        join_owned = owner == std::this_thread::get_id();
        record("join");
    }
    void reset_finished(bool ok) {
        const std::lock_guard lock(state);
        ++resets;
        reset_ok = ok && owner == std::this_thread::get_id();
        record("reset");
    }
    void io() {
        const std::lock_guard lock(state);
        if (closed) {
            ++post_close_io;
        }
    }
    void cleanup_close() {
        std::unique_lock lock(state);
        closed = true;
        cleanup_held = true;
        reset_owner = std::this_thread::get_id();
        record("close");
        (void)wait(lock, [&] { return release_cleanup; });
        cleanup_held = false;
    }
};
ShutdownObservation *shutdown_observation = nullptr;

// Actual-main scheduling seam, absent from the shipped executable. Waiting to
// the real cutoff makes the ordering deterministic, not a scheduler sleep race.
struct DeadlineObservation {
    enum class Edge { dispatch, accepted, owner };
    Edge edge;
    std::chrono::steady_clock::time_point cutoff{};
    std::mutex mutex;
    std::condition_variable cv;
    bool crossed = false;
    bool owner_done = false;
    bool gate_failed = false;

    explicit DeadlineObservation(Edge value) : edge(value) {}
    void cross(Edge point) {
        if (edge == point) {
            std::this_thread::sleep_until(cutoff);
            const std::lock_guard lock(mutex);
            crossed = std::chrono::steady_clock::now() >= cutoff;
        }
    }
    void finish_owner() {
        const std::lock_guard lock(mutex);
        owner_done = true;
        cv.notify_all();
    }
    void hold_dispatcher() {
        if (edge == Edge::owner) {
            std::unique_lock lock(mutex);
            gate_failed = !cv.wait_for(lock, std::chrono::seconds{3}, [&] { return owner_done; });
        }
    }
};
DeadlineObservation *deadline_observation = nullptr;
struct RequiredFailureObservation {
    bool negotiation_timeout = false;
};
RequiredFailureObservation *required_failure_observation = nullptr;

class ObservedSessionMutex {
  public:
    void lock() {
        if (shutdown_observation) {
            const std::lock_guard lock(shutdown_observation->state);
            if (shutdown_observation->published &&
                shutdown_observation->dispatcher == std::this_thread::get_id()) {
                shutdown_observation->main_attempt = true;
            }
            shutdown_observation->record("attempt");
        }
        mutex_.lock();
        if (shutdown_observation) {
            const std::lock_guard lock(shutdown_observation->state);
            shutdown_observation->owner = std::this_thread::get_id();
            shutdown_observation->record("acquire");
        }
    }
    void unlock() {
        if (shutdown_observation) {
            const std::lock_guard lock(shutdown_observation->state);
            shutdown_observation->record("release");
            shutdown_observation->owner = {};
            mutex_.unlock();
        } else {
            mutex_.unlock();
        }
    }
  private:
    std::mutex mutex_;
};
} // namespace

#define AA_WIRED_RECEIVER_SHUTDOWN_TEST
#define main wired_receiver_main
#include "../../tools/wired-receiver/main.cpp" // NOLINT(bugprone-suspicious-include)
#undef main
#undef AA_WIRED_RECEIVER_SHUTDOWN_TEST

#include "harness.hpp"
#include "../../tools/wired-enrol/EnrolFlow.hpp"
#include "../../tools/wireless-receiver/ManagedVideo.hpp"
#include <aa/ipc/ControlBusClient.hpp>
#include "../session/Fakes.hpp"
#include "../video_socket/pair.hpp"
#include "../trust/syscall_faults.hpp"
#include "../transport/UsbAoaFakes.hpp"
#include "../../src/transport/usb_adapter/LibusbWorld.hpp"
#include "../../src/ipc/dbus_adapter/BusConnection.hpp"
#include <aap_protobuf/service/control/message/ServiceDiscoveryResponse.pb.h>
#include <gtest/gtest.h>
#include <array>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <pthread.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <regex>
#include <cstring>
#include <algorithm>
#include <deque>
#include <functional>
#include <sstream>
#include <tuple>
#include <unistd.h>
#include <poll.h>
#include <sys/syscall.h>
#include <spawn.h>

namespace {
namespace media_wire = aap_protobuf::service::media::sink::message;

using LogClock = std::chrono::steady_clock;
using ReceiverLogScope = aa::wired_receiver::StdoutLogScope;
void flush_receiver_stdout() {
    if (auto *log = aa::wired_receiver::active_stdout_log.load()) { EXPECT_FALSE(log->flush()); }
}
void capture_receiver_stdout() {
    flush_receiver_stdout();
    testing::internal::CaptureStdout();
}
std::string captured_receiver_stdout() {
    flush_receiver_stdout();
    return testing::internal::GetCapturedStdout();
}
bool log_readable(int fd, std::chrono::seconds budget = std::chrono::seconds{5}) {
    const auto deadline = LogClock::now() + budget;
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - LogClock::now());
        if (left.count() <= 0) { return false; }
        pollfd item{fd, POLLIN, 0};
        const int result = ::poll(&item, 1, static_cast<int>(left.count()));
        if (result < 0 && errno == EINTR) { continue; }
        return result > 0 && (item.revents & POLLIN) != 0;
    }
}

// The first stdout read releases the gate, including on assertion unwinding.
struct LogChild {
    int output[2]{-1, -1};
    int control[2]{-1, -1};
    int exited = -1;
    pid_t pid = -1;
    int status = -1;
    bool forced = false;
    bool eof = false;
    bool io_ok = true;
    std::string bytes;
    static void close_fd(int &fd) {
        if (fd >= 0) { ::close(fd); fd = -1; }
    }
    void finish() {
        if (pid <= 0) { return; }
        close_fd(output[1]);
        close_fd(control[1]);
        const auto deadline = LogClock::now() + std::chrono::seconds{5};
        std::array<char, 4096> buffer{};
        while (!eof && LogClock::now() < deadline) {
            const auto count = ::read(output[0], buffer.data(), buffer.size());
            if (count > 0) { bytes.append(buffer.data(), static_cast<std::size_t>(count)); continue; }
            if (count == 0) { eof = true; break; }
            if (errno == EINTR) { continue; }
            if (errno != EAGAIN) { io_ok = false; break; }
            pollfd item{output[0], POLLIN, 0};
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - LogClock::now());
            if (left.count() > 0) { (void)::poll(&item, 1, static_cast<int>(left.count())); }
        }
        if (exited < 0 || !log_readable(exited)) {
            forced = true;
            (void)::kill(pid, SIGKILL);
        }
        pid_t waited;
        do { waited = ::waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
        io_ok = io_ok && waited == pid;
        pid = -1;
    }
    ~LogChild() {
        finish();
        for (auto &fd : output) { close_fd(fd); }
        for (auto &fd : control) { close_fd(fd); }
        close_fd(exited);
    }
};

TEST(WiredReceiver, LogLineReturnsBeforeFullStdoutGateReleaseLosslessly) {
    // Given: a fresh filtered child process forks before starting a writer.
    if (!std::getenv("AA_LOG_PIPE_CHILD")) {
        std::string executable = "/proc/self/exe";
        std::string filter = "--gtest_filter=WiredReceiver.LogLineReturnsBeforeFullStdoutGateReleaseLosslessly";
        std::string color = "--gtest_color=no";
        char *args[]{executable.data(), filter.data(), color.data(), nullptr};
        std::string marker_env = "AA_LOG_PIPE_CHILD=1";
        std::vector<char *> environment;
        for (char **entry = ::environ; *entry; ++entry) { environment.push_back(*entry); }
        environment.push_back(marker_env.data());
        environment.push_back(nullptr);
        pid_t isolated = -1;
        ASSERT_EQ(::posix_spawn(&isolated, executable.c_str(), nullptr, nullptr,
                               args, environment.data()), 0);
        int exited = static_cast<int>(::syscall(SYS_pidfd_open, isolated, 0));
        const bool normal = exited >= 0 && log_readable(exited, std::chrono::seconds{20});
        if (!normal) { (void)::kill(isolated, SIGKILL); }
        LogChild::close_fd(exited);
        int status = -1;
        pid_t waited;
        do { waited = ::waitpid(isolated, &status, 0); } while (waited < 0 && errno == EINTR);
        ASSERT_EQ(waited, isolated);
        EXPECT_TRUE(normal);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
        return;
    }
    ASSERT_EQ(std::distance(std::filesystem::directory_iterator{"/proc/self/task"},
                            std::filesystem::directory_iterator{}), 1);
    LogChild child;
    ASSERT_EQ(::pipe2(child.output, O_CLOEXEC), 0);
    ASSERT_EQ(::pipe2(child.control, O_CLOEXEC), 0);
    const int flags = ::fcntl(child.output[1], F_GETFL);
    ASSERT_GE(flags, 0);
    ASSERT_EQ(::fcntl(child.output[1], F_SETFL, flags | O_NONBLOCK), 0);
    const std::string filler(4096, 'F');
    std::size_t filled = 0;
    for (;;) {
        const auto count = ::write(child.output[1], filler.data(), filler.size());
        if (count > 0) { filled += static_cast<std::size_t>(count); continue; }
        if (count < 0 && errno == EINTR) { continue; }
        ASSERT_EQ(count, -1);
        ASSERT_EQ(errno, EAGAIN);
        break;
    }
    ASSERT_GT(filled, 0U);
    ASSERT_EQ(::write(child.output[1], "F", 1), -1);
    ASSERT_EQ(errno, EAGAIN);
    ASSERT_EQ(::fcntl(child.output[1], F_SETFL, flags & ~O_NONBLOCK), 0);
    ASSERT_EQ(::fcntl(child.output[1], F_GETFL) & O_NONBLOCK, 0);
    ASSERT_EQ(std::fflush(nullptr), 0);
    const std::string json = "{\"event\":\"issue60_log_boundary\",\"sequence\":1}";
    child.pid = ::fork();
    ASSERT_GE(child.pid, 0);
    if (child.pid == 0) {
        ::close(child.output[0]);
        ::close(child.control[0]);
        if (::dup2(child.output[1], STDOUT_FILENO) < 0) { ::_exit(90); }
        ::close(child.output[1]);
        aa::wired_receiver::StdoutLogScope logging{g_running};
        if (::write(child.control[1], "R", 1) != 1) { ::_exit(91); }
        // When: actual log_line sees a held/full blocking native pipe.
        log_line(json);
        if (::write(child.control[1], "W", 1) != 1) { ::_exit(92); }
        ::close(child.control[1]);
        const auto error = logging.log.finish();
        std::exit(error ? 94 : 0);
    }
    child.exited = static_cast<int>(::syscall(SYS_pidfd_open, child.pid, 0));
    LogChild::close_fd(child.output[1]);
    LogChild::close_fd(child.control[1]);
    char marker = 0;
    const bool started = log_readable(child.control[0]) &&
        ::read(child.control[0], &marker, 1) == 1 && marker == 'R';
    const bool witness_before_release = started && log_readable(child.control[0]) &&
        ::read(child.control[0], &marker, 1) == 1 && marker == 'W';
    const int read_flags = ::fcntl(child.output[0], F_GETFL);
    child.io_ok = read_flags >= 0 &&
        ::fcntl(child.output[0], F_SETFL, read_flags | O_NONBLOCK) == 0;
    if (!child.io_ok) { (void)::kill(child.pid, SIGKILL); child.forced = true; }
    child.finish();
    const bool witness_after_release = witness_before_release ||
        (log_readable(child.control[0]) && ::read(child.control[0], &marker, 1) == 1 && marker == 'W');
    // Then: unchanged witness predicate, exact bytes, and normal owned cleanup.
    EXPECT_TRUE(started);
    EXPECT_GE(child.exited, 0);
    EXPECT_TRUE(child.io_ok);
    EXPECT_TRUE(child.eof);
    EXPECT_FALSE(child.forced);
    ASSERT_TRUE(WIFEXITED(child.status)) << child.status;
    EXPECT_EQ(WEXITSTATUS(child.status), 0);
    EXPECT_TRUE(witness_after_release);
    // Exact bytes, then the production logger's completion record (#90 review).
    const auto exact = std::string(filled, 'F') + json + '\n';
    ASSERT_GE(child.bytes.size(), exact.size());
    EXPECT_EQ(child.bytes.substr(0, exact.size()), exact);
    const auto completion = child.bytes.substr(exact.size());
    EXPECT_TRUE(completion.starts_with("{\"event\":\"log_complete\",\"runtime_dropped\":0,"
                                       "\"state_overflow\":0,\"media_rate_limited\":0,"
                                       "\"media_backpressure\":0,\"shutdown_dropped\":0,"))
        << completion;
    EXPECT_TRUE(completion.ends_with("}\n")) << completion;
    EXPECT_EQ(std::count(completion.begin(), completion.end(), '\n'), 1);
    std::cout << "ISSUE60 filled=" << filled << " captured=" << child.bytes.size()
              << " witness_before_release=" << witness_before_release
              << " witness_after_release=" << witness_after_release
              << " eof=" << child.eof << " forced=" << child.forced
              << " child_status=" << child.status << '\n';
    EXPECT_TRUE(witness_before_release)
        << "LOG_LINE_BLOCKED_ON_FULL_STDOUT: witness required before parent drains any byte";
}

struct LogWriteProbe {
    std::mutex mutex;
    std::condition_variable cv;
    bool released = false;
    bool timed_out = false;
    bool interrupt = false;
    bool partial = false;
    bool zero = false;
    int error = 0;
    int calls = 0;
    int allow = 0; // writes admitted while not released (each frees one record)
    std::string bytes;
    static inline LogWriteProbe *active = nullptr;
    void allow_one() {
        const std::lock_guard lock(mutex);
        ++allow;
        cv.notify_all();
    }
    void release() {
        const std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }
    static ssize_t write(int fd, const void *data, std::size_t size) {
        return write_to_sink(*active, fd, data, size);
    }
    static ssize_t write_to_sink(LogWriteProbe &probe, int fd, const void *data, std::size_t size) {
        EXPECT_EQ(fd, STDOUT_FILENO);
        std::unique_lock lock(probe.mutex);
        ++probe.calls;
        if (!probe.cv.wait_for(lock, std::chrono::seconds{5},
                               [&] { return probe.released || probe.allow > 0; })) {
            probe.timed_out = true;
        }
        if (!probe.released && probe.allow > 0) { --probe.allow; }
        probe.cv.notify_all();
        if (probe.interrupt) { probe.interrupt = false; errno = EINTR; return -1; }
        if (probe.zero) { return 0; }
        if (probe.error) { errno = probe.error; return -1; }
        const auto count = probe.partial ? std::min(size, std::size_t{7}) : size;
        probe.bytes.append(static_cast<const char *>(data), count);
        return static_cast<ssize_t>(count);
    }
};

struct LogWriterHarness {
    LogWriteProbe probe;
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write};
    std::thread producer, follower;
    LogWriterHarness() { LogWriteProbe::active = &probe; }
    void drain() {
        probe.release();
        if (producer.joinable()) { producer.join(); }
        if (follower.joinable()) { follower.join(); }
    }
    ~LogWriterHarness() {
        drain();
        EXPECT_EQ(log.finish().value(), probe.zero ? EIO : probe.error);
        EXPECT_FALSE(probe.timed_out);
        LogWriteProbe::active = nullptr;
    }
};

void expect_stdout_capacity(bool entries) {
    // Given: the native-write seam holds the front entry, still fully charged.
    LogWriterHarness harness;
    const std::string record(entries ? 0 : aa::wired_receiver::StdoutLog::byte_capacity - 1, 'B');
    const std::size_t count = entries ? aa::wired_receiver::StdoutLog::entry_capacity : 1;
    std::atomic<bool> returned{false};
    // When: one more entry is submitted than the selected budget permits.
    harness.producer = std::thread([&] {
        for (std::size_t i = 0; i < count; ++i) { EXPECT_FALSE(harness.log.submit(record)); }
        EXPECT_FALSE(harness.log.submit("tail"));
        returned.store(true);
    });
    const bool waited = harness.log.wait_for_capacity_wait();
    const auto outstanding = harness.log.outstanding();
    const bool early_return = returned.load();
    harness.drain();
    // Then: capacity backpressures without evicting the front or any tail byte.
    EXPECT_TRUE(waited);
    EXPECT_FALSE(early_return);
    EXPECT_EQ(outstanding.first, entries ? count : aa::wired_receiver::StdoutLog::byte_capacity);
    EXPECT_EQ(outstanding.second, count);
    EXPECT_FALSE(harness.log.finish());
    const auto expected = entries ? std::string(count, '\n') : record + '\n';
    EXPECT_EQ(harness.probe.bytes, expected + "tail\n");
    EXPECT_FALSE(harness.log.finish());
    EXPECT_EQ(harness.log.submit("closed").value(), ESHUTDOWN);
}
TEST(WiredReceiver, StdoutLogByteCapacityIncludesBlockedFront) { expect_stdout_capacity(false); }
TEST(WiredReceiver, StdoutLogEntryCapacityIncludesBlockedFront) { expect_stdout_capacity(true); }

TEST(WiredReceiver, StdoutLogOversizeRemainsContiguousAcrossCapacityWait) {
    // Given: an oversized record with a competing producer behind it.
    LogWriterHarness harness;
    const std::string record(aa::wired_receiver::StdoutLog::byte_capacity + 17, 'X');
    harness.producer = std::thread([&] { EXPECT_FALSE(harness.log.submit(record)); });
    const bool waited = harness.log.wait_for_capacity_wait();
    const auto outstanding = harness.log.outstanding();
    // When: a second producer contends while the oversized call holds admission.
    harness.follower = std::thread([&] { EXPECT_FALSE(harness.log.submit("tail")); });
    harness.drain();
    // Then: chunks fit the budget and reconstruct one uninterrupted record.
    EXPECT_TRUE(waited);
    EXPECT_EQ(outstanding, (std::pair<std::size_t, std::size_t>{1'048'576, 1}));
    EXPECT_FALSE(harness.log.finish());
    EXPECT_EQ(harness.probe.bytes, record + "\ntail\n");
}

TEST(WiredReceiver, StdoutLogFlushHandlesPartialWritesAndEintrBeforeFinish) {
    // Given: a writer that interrupts once and then accepts only seven bytes.
    LogWriterHarness harness;
    harness.probe.interrupt = true;
    harness.probe.partial = true;
    EXPECT_FALSE(harness.log.submit("{\"timestamp_ns\":123456789,\"sequence\":1}"));
    EXPECT_FALSE(harness.log.submit("second"));
    // When: a flush barrier waits behind the charged front, then it is released.
    std::atomic<bool> returned{false};
    harness.follower = std::thread([&] {
        EXPECT_FALSE(harness.log.flush());
        returned.store(true);
    });
    const bool waited = harness.log.wait_for_barrier(false);
    const bool early_return = returned.load();
    harness.drain();
    // Then: the barrier observes exact FIFO bytes, not just an emptied staging queue.
    EXPECT_TRUE(waited);
    EXPECT_FALSE(early_return);
    EXPECT_EQ(harness.probe.bytes, "{\"timestamp_ns\":123456789,\"sequence\":1}\nsecond\n");
    EXPECT_FALSE(harness.log.finish());
    EXPECT_FALSE(harness.log.finish());
}

TEST(WiredReceiver, StdoutLogFinishWaitsForFrontAndJoinsOnlyOnce) {
    // Given: an accepted record still held inside the native write seam.
    LogWriterHarness harness;
    EXPECT_FALSE(harness.log.submit("final"));
    std::atomic<bool> returned{false};
    // When: finish closes admission while the front is still outstanding.
    harness.follower = std::thread([&] {
        EXPECT_FALSE(harness.log.finish());
        returned.store(true);
    });
    const bool waited = harness.log.wait_for_barrier(true);
    const bool early_return = returned.load();
    harness.drain();
    // Then: normal finish waits for exact delivery; repeat finish is harmless.
    EXPECT_TRUE(waited);
    EXPECT_FALSE(early_return);
    EXPECT_EQ(harness.probe.bytes, "final\n");
    EXPECT_FALSE(harness.log.finish());
    EXPECT_EQ(harness.log.submit("closed").value(), ESHUTDOWN);
}

// ---- Audit L13: phone-driven telemetry must not consume the sink or block shutdown ----

std::atomic<std::int64_t> g_log_fake_ns{0};
aa::wired_receiver::StdoutLog::Clock::time_point log_fake_now() {
    return aa::wired_receiver::StdoutLog::Clock::time_point{std::chrono::nanoseconds{g_log_fake_ns.load()}};
}
std::size_t count_substr(const std::string &text, const std::string &needle) {
    std::size_t count = 0;
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) { ++count; }
    return count;
}
std::uint64_t sum_reported(const std::string &text, const std::string &field) {
    std::uint64_t total = 0;
    const std::string key = "\"" + field + "\":";
    for (auto at = text.find("media_telemetry_dropped"); at != std::string::npos;
         at = text.find("media_telemetry_dropped", at + 1)) {
        const auto value = text.find(key, at);
        total += std::stoull(text.substr(value + key.size()));
    }
    return total;
}

TEST(WiredReceiver, StdoutLogMediaTelemetryIsRateLimitedPerKindAndCounted) {
    // Given: a 10/s, burst-20 limiter on a controllable clock and a free-flowing sink.
    LogWriteProbe probe;
    probe.released = true;
    LogWriteProbe::active = &probe;
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {10.0, 20.0}};
    // When: a phone floods one media kind in a single instant.
    for (int i = 0; i < 1000; ++i) { EXPECT_FALSE(log.submit_media("audio_write_completed", "{\"event\":\"audio_write_completed\"}")); }
    // Then: only the burst is admitted; the rest is counted, none of it errors.
    EXPECT_EQ(log.media_drops().rate_limited, 980U);
    EXPECT_EQ(log.media_drops().backpressure, 0U);
    // And a different kind has its own bucket.
    for (int i = 0; i < 20; ++i) { EXPECT_FALSE(log.submit_media("video_sent", "{\"event\":\"video_sent\"}")); }
    EXPECT_EQ(log.media_drops().rate_limited, 980U);
    // When: a second passes the bucket refills at the sustained rate (10 tokens).
    g_log_fake_ns = 1'000'000'000;
    for (int i = 0; i < 100; ++i) { EXPECT_FALSE(log.submit_media("audio_write_completed", "{\"event\":\"audio_write_completed\"}")); }
    EXPECT_EQ(log.media_drops().rate_limited, 980U + 90U);
    // Lossless lifecycle records are unaffected by the media limiter.
    EXPECT_FALSE(log.submit("{\"event\":\"ready\"}"));
    EXPECT_FALSE(log.finish());
    LogWriteProbe::active = nullptr;
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"audio_write_completed\""), 30U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"video_sent\""), 20U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"ready\""), 1U);
    // And the loss is reported in-band, exactly once accounted.
    EXPECT_EQ(sum_reported(probe.bytes, "rate_limited"), 980U + 90U);
}

TEST(WiredReceiver, StdoutLogMediaTelemetryNeverBlocksOnAStalledSink) {
    // Given: a sink that never returns and an unlimited rate, so only capacity bounds admission.
    auto *probe = new LogWriteProbe; // Intentionally leaked: a worker may outlive this test.
    LogWriteProbe::active = probe;
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {1e9, 1e9}};
    constexpr std::size_t total = aa::wired_receiver::StdoutLog::entry_capacity + 904;
    // When: media threads submit more than the queue holds.
    auto flood = std::async(std::launch::async, [&] {
        for (std::size_t i = 0; i < total; ++i) { EXPECT_FALSE(log.submit_media("audio_write_completed", "{}")); }
    });
    // Then: they return promptly (no waiting for space) and the overflow is counted.
    ASSERT_EQ(flood.wait_for(std::chrono::seconds{2}), std::future_status::ready);
    EXPECT_EQ(log.media_drops().backpressure, 904U);
    EXPECT_EQ(log.media_drops().rate_limited, 0U);
    probe->release();
    EXPECT_FALSE(log.finish());
    EXPECT_FALSE(probe->timed_out);
    LogWriteProbe::active = nullptr;
}

TEST(WiredReceiver, StdoutLogFinishIsBoundedWhenTheSinkNeverReturns) {
    // Given: a stalled sink, a full queue and a lossless producer waiting for space.
    LogWriteProbe owned_probe;
    auto *probe = &owned_probe;
    LogWriteProbe::active = probe;
    std::atomic<bool> running{true};
    std::error_code waiting_producer;
    {
        aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write};
        for (std::size_t i = 0; i < aa::wired_receiver::StdoutLog::entry_capacity; ++i) {
            ASSERT_FALSE(log.submit("x"));
        }
        std::thread producer([&] { waiting_producer = log.submit("blocked"); });
        ASSERT_TRUE(log.wait_for_capacity_wait());
        // When: shutdown asks for a 300 ms flush.
        const auto started = std::chrono::steady_clock::now();
        const auto error = log.finish(std::chrono::milliseconds{300});
        const auto elapsed = std::chrono::steady_clock::now() - started;
        producer.join();
        // Then: it gives up inside the bound, reports the timeout, and wakes the producer.
        EXPECT_EQ(error.value(), ETIMEDOUT);
        EXPECT_LT(elapsed, std::chrono::milliseconds{1500});
        EXPECT_TRUE(log.timed_out());
        EXPECT_EQ(waiting_producer.value(), ESHUTDOWN);
        EXPECT_EQ(log.submit("late").value(), ETIMEDOUT);
        EXPECT_EQ(log.finish(std::chrono::milliseconds{300}).value(), ETIMEDOUT); // Repeat is a no-op.
        // Release and observe detached-worker exit before resetting the write seam.
        probe->release();
        EXPECT_TRUE(log.wait_for_worker_exit());
    }
    EXPECT_TRUE(running.load()); // Never touched the owner's flag after abandonment.
    LogWriteProbe::active = nullptr;
}

// Fills a stalled log to its entry capacity (front entry held in the native write).
void fill_log_queue(aa::wired_receiver::StdoutLog &log) {
    for (std::size_t i = 0; i < aa::wired_receiver::StdoutLog::entry_capacity; ++i) {
        ASSERT_FALSE(log.submit("x"));
    }
}

TEST(WiredReceiver, StdoutLogLosslessSubmitIsBoundedOnceRunningStopsWithAStuckSink) {
    // Given: a stalled sink, a full queue, and a log whose shutdown wait is 200 ms.
    LogWriteProbe owned_probe;
    auto *probe = &owned_probe;
    LogWriteProbe::active = probe;
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, &aa::wired_receiver::StdoutLog::Clock::now,
                                      {}, std::chrono::milliseconds{200}};
    fill_log_queue(log);
    // When: shutdown begins (running false) and lossless records keep arriving.
    running.store(false);
    auto submitted = std::async(std::launch::async, [&] {
        const auto started = LogClock::now();
        const auto first = log.submit("{\"event\":\"stopping\"}");
        const auto first_took = LogClock::now() - started;
        const auto second_started = LogClock::now();
        const auto second = log.submit("{\"event\":\"decode_stats\"}");
        return std::make_tuple(first, first_took, second, LogClock::now() - second_started);
    });
    const bool bounded = submitted.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
    if (!bounded) { probe->release(); }
    ASSERT_TRUE(bounded) << "LOSSLESS_SUBMIT_BLOCKED_AFTER_SHUTDOWN_BEGAN";
    const auto [first, first_took, second, second_took] = submitted.get();
    // Then: the first waits about the bound and gives up, later ones do not wait at all.
    EXPECT_EQ(first.value(), ETIMEDOUT);
    EXPECT_GE(first_took, std::chrono::milliseconds{150});
    EXPECT_LT(first_took, std::chrono::milliseconds{2000});
    EXPECT_EQ(second.value(), ETIMEDOUT);
    EXPECT_LT(second_took, std::chrono::milliseconds{100});
    EXPECT_EQ(log.shutdown_drops(), 2U);
    // And the stuck sink still bounds finish(), whose worker is abandoned.
    EXPECT_EQ(log.finish(std::chrono::milliseconds{200}).value(), ETIMEDOUT);
    probe->release();
    EXPECT_TRUE(log.wait_for_worker_exit());
    LogWriteProbe::active = nullptr;
}

TEST(WiredReceiver, StdoutLogShutdownDropFailsFinishAfterSinkRecoversAndDrains) {
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, &aa::wired_receiver::StdoutLog::Clock::now,
                                      {}, std::chrono::milliseconds{200}};
    fill_log_queue(log);
    running.store(false);

    // The lifecycle record times out while the sink is still stalled.
    EXPECT_EQ(log.submit("{\"event\":\"stopping\"}").value(), ETIMEDOUT);
    EXPECT_EQ(log.shutdown_drops(), 1U);
    probe.release();

    // Recovery drains all admitted records, but cannot undo the lost record.
    EXPECT_EQ(log.finish().value(), ETIMEDOUT);
    EXPECT_FALSE(log.timed_out());
    EXPECT_FALSE(probe.timed_out);
    std::string expected;
    for (std::size_t i = 0; i < aa::wired_receiver::StdoutLog::entry_capacity; ++i) {
        expected += "x\n";
    }
    EXPECT_EQ(probe.bytes, expected);
    EXPECT_EQ(log.shutdown_drops(), 1U);
    EXPECT_EQ(log.finish().value(), ETIMEDOUT);
    LogWriteProbe::active = nullptr;
}

TEST(WiredReceiver, StdoutLogShutdownWaitStillDeliversOnAHealthySink) {
    // Given: a full queue behind a slow (not stuck) sink and a 5 s shutdown wait.
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, &aa::wired_receiver::StdoutLog::Clock::now,
                                      {}, std::chrono::seconds{5}};
    fill_log_queue(log);
    running.store(false);
    // When: a lifecycle record is submitted during shutdown, and the sink resumes 100 ms later.
    std::thread resume([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        probe.release();
    });
    const auto result = log.submit("{\"event\":\"stopping\"}");
    resume.join();
    // Then: it is delivered in order, nothing is dropped.
    EXPECT_FALSE(result);
    EXPECT_FALSE(log.finish());
    EXPECT_EQ(log.shutdown_drops(), 0U);
    const std::string stopping = "{\"event\":\"stopping\"}\n";
    ASSERT_GE(probe.bytes.size(), stopping.size());
    EXPECT_EQ(probe.bytes.substr(probe.bytes.size() - stopping.size()), stopping);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"stopping\""), 1U);
    LogWriteProbe::active = nullptr;
}

TEST(WiredReceiver, VideoOutletPerAccessUnitObserverNeverBlocksOnAFullStalledStdoutQueue) {
    // Given: the real producer observer bound to a log with a full queue and a stalled sink.
    LogWriteProbe owned_probe;
    auto *probe = &owned_probe;
    LogWriteProbe::active = probe;
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog owned_log{running, LogWriteProbe::write};
    auto *log = &owned_log;
    fill_log_queue(*log);
    VideoOutlet outlet{[&](const std::string &line) { (void)log->submit(line); },
                       [&](std::string_view kind, const std::string &line) { (void)log->submit_media(kind, line); }};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    constexpr int units = 600;
    // When: an admitted phone sends one access unit per frame (each fires the observer).
    auto sent = std::async(std::launch::async, [&] {
        int ok = 0;
        for (int i = 0; i < units; ++i) {
            if (outlet.on_message({{aa::protocol::ChannelRole::video, 1, {}}, wiredtest::kVideoIdr})) { ++ok; }
            if (!pair.value().consumer.receive(aa::core::Milliseconds{500})) { break; }
        }
        return ok;
    });
    const bool bounded = sent.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
    if (!bounded) { probe->release(); }
    ASSERT_TRUE(bounded) << "PER_AU_VIDEO_OBSERVER_BLOCKED_ON_STALLED_STDOUT";
    // Then: every unit was processed; each per-AU observation (plus the periodic
    // video_sent / decode_stats records) was admitted or counted as dropped.
    EXPECT_EQ(sent.get(), units);
    const auto drops = log->media_drops();
    EXPECT_GE(drops.rate_limited + drops.backpressure, static_cast<std::uint64_t>(units));
    EXPECT_GT(drops.backpressure, 0U);
    probe->release(); // Healthy again: the final lossless stats record is then delivered.
    outlet.close();
    EXPECT_FALSE(log->finish());
    LogWriteProbe::active = nullptr;
}

TEST(WiredReceiver, ReceiverLogMediaPathIsRateLimitedAndAccountedThroughTheRealCallSite) {
    // Given: the receiver's real log_media call site bound to a real scope, capturing stdout.
    g_running.store(true);
    constexpr int total = 50'000;
    capture_receiver_stdout();
    std::uint64_t dropped = 0;
    {
        ReceiverLogScope logging{g_running};
        // When: a phone drives far more audio completions than the limit in a tight burst.
        for (int i = 0; i < total; ++i) {
            log_media("audio_write_completed", "{\"event\":\"audio_write_completed\",\"scheduled_ns\":1}");
        }
        dropped = logging.log.media_drops().rate_limited + logging.log.media_drops().backpressure;
        EXPECT_FALSE(logging.log.finish());
    }
    const auto output = captured_receiver_stdout();
    // Then: every record is either written or counted as dropped, and most were dropped.
    const auto written = count_substr(output, "\"event\":\"audio_write_completed\"");
    EXPECT_EQ(written + dropped, static_cast<std::uint64_t>(total));
    EXPECT_LT(written, 2'000U);
    EXPECT_GT(dropped, 40'000U);
    EXPECT_EQ(sum_reported(output, "rate_limited") + sum_reported(output, "backpressure"), dropped);
    EXPECT_TRUE(g_running.load());
}

TEST(WiredReceiver, LiveUiConfigPeerRecordPreservesAllInsetsAndPresence) {
    using Event = aa::channels::AvSink::UiConfigEvent;
    using Insets = aa::config::ScreenInsets;
    const aa::protocol::VideoUiConfig config{Insets{0, 0, 640, 0}, {}, Insets{1, 2, 3, 4}, 0};
    const auto original = live_ui_config_event(Event::peer_update, config);
    EXPECT_EQ(original, R"({"event":"live_ui_config","outcome":"peer_update",)"
                        R"("margins":{"top":0,"bottom":0,"left":640,"right":0},)"
                        R"("content_insets":null,"stable_content_insets":{"top":1,"bottom":2,"left":3,"right":4},"theme":0})");

    auto different_margin = config;
    different_margin.margins->right = 100;
    EXPECT_NE(live_ui_config_event(Event::peer_update, different_margin), original);
    auto explicit_zero = config;
    explicit_zero.content_insets = Insets{};
    const auto zero_record = live_ui_config_event(Event::peer_update, explicit_zero);
    EXPECT_NE(zero_record, original);
    EXPECT_NE(zero_record.find(R"("content_insets":{"top":0,"bottom":0,"left":0,"right":0})"),
              std::string::npos);
    EXPECT_EQ(live_ui_config_event(Event::peer_update, {}),
              R"({"event":"live_ui_config","outcome":"peer_update","margins":null,"content_insets":null,"stable_content_insets":null,"theme":null})");
}

TEST(WiredReceiver, StdoutLogRequiresExplicitBinding) {
    // Given: a fresh process without an active writer binding.
    const auto previous = testing::FLAGS_gtest_death_test_style;
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    // When: a callback is used outside the receiver resource lifetime.
    // Then: this is a lifecycle bug, never a synchronous stdout fallback.
    EXPECT_DEATH(log_line("unbound"), "");
    testing::FLAGS_gtest_death_test_style = previous;
}

TEST(WiredReceiver, StdoutLogTerminalErrorsWakeFullProducerAndFailEveryBarrier) {
    // Given: a full queue whose front will fail instead of completing.
    for (const int error : {EAGAIN, EPIPE, EBADF, EIO}) {
        testing::internal::CaptureStderr();
        LogWriterHarness harness;
        harness.probe.error = error;
        harness.probe.zero = error == EIO;
        const std::string record(aa::wired_receiver::StdoutLog::byte_capacity - 1, 'E');
        EXPECT_FALSE(harness.log.submit(record));
        std::error_code submission;
        harness.producer = std::thread([&] { submission = harness.log.submit("waiting"); });
        const bool waited = harness.log.wait_for_capacity_wait();
        // When: the writer reports a terminal syscall error (or zero progress).
        harness.drain();
        // Then: no false delivery/clean finish, no retry/fallback, no stuck waiter.
        EXPECT_TRUE(waited);
        EXPECT_EQ(submission.value(), error);
        EXPECT_FALSE(harness.running.load());
        EXPECT_EQ(harness.log.flush().value(), error);
        EXPECT_EQ(harness.log.finish().value(), error);
        EXPECT_EQ(harness.log.finish().value(), error);
        EXPECT_EQ(harness.log.submit("late").value(), error);
        EXPECT_TRUE(harness.probe.bytes.empty());
        EXPECT_EQ(harness.probe.calls, 1);
        EXPECT_EQ(testing::internal::GetCapturedStderr(),
                  "stdout_log errno=" + std::to_string(error) + '\n');
    }
}

TEST(WiredReceiver, StdoutLogOwnsViewsAndCaptureBarriersSeparateFreshScopes) {
    // Given: transient serialized inputs, repeated fresh bindings and captures.
    for (int round = 0; round < 2; ++round) {
        ReceiverLogScope logging{g_running};
        capture_receiver_stdout();
        std::string expected;
        // When: actual log_line accepts about 100 KB, then source buffers change.
        for (int i = 0; i < 100; ++i) {
            std::string record = "{\"timestamp_ns\":123456789,\"sequence\":" +
                std::to_string(i) + ",\"payload\":\"" + std::string(1000, 'V') + "\"}";
            expected += record + '\n';
            log_line(record);
            record.assign(record.size(), 'Z');
        }
        // Then: the real stdout barrier preserves every original byte and timestamp.
        EXPECT_EQ(captured_receiver_stdout(), expected);
        EXPECT_FALSE(logging.log.finish());
    }
    EXPECT_EQ(aa::wired_receiver::active_stdout_log.load(), nullptr);
}

struct StdoutRestore {
    int saved = ::dup(STDOUT_FILENO);
    void restore() {
        if (saved >= 0) {
            (void)::dup2(saved, STDOUT_FILENO);
            LogChild::close_fd(saved);
        }
    }
    ~StdoutRestore() { restore(); }
};

TEST(WiredReceiver, StdoutLogBrokenPipeFailsWithoutChangingCallerSigpipeMask) {
    // Given: a real pipe with no reader and an unchanged caller signal mask.
    LogChild pipe;
    ASSERT_EQ(::pipe2(pipe.output, O_CLOEXEC), 0);
    LogChild::close_fd(pipe.output[0]);
    sigset_t before, after;
    ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, nullptr, &before), 0);
    struct sigaction disposition_before{}, disposition_after{};
    ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &disposition_before), 0);
    StdoutRestore restore;
    ASSERT_GE(restore.saved, 0);
    ASSERT_EQ(::dup2(pipe.output[1], STDOUT_FILENO), STDOUT_FILENO);
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running};
    // When: only the writer thread attempts the broken native stdout write.
    EXPECT_FALSE(log.submit("broken"));
    const auto error = log.finish();
    restore.restore();
    // Then: the failure is EPIPE, not process death or a process-wide signal change.
    EXPECT_EQ(error.value(), EPIPE);
    EXPECT_EQ(log.flush(), error);
    EXPECT_FALSE(running.load());
    ASSERT_EQ(::pthread_sigmask(SIG_BLOCK, nullptr, &after), 0);
    ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &disposition_after), 0);
    EXPECT_EQ(::sigismember(&before, SIGPIPE), ::sigismember(&after, SIGPIPE));
    EXPECT_EQ(disposition_before.sa_handler, disposition_after.sa_handler);
}

// #245: a stdout-log failure that lands after the resume wait's last check, just before
// g_running is re-armed for the next session, still ends the receiver with an error.
TEST(WiredReceiver, StdoutLogFailureBeforeResumeRearmStillStopsTheReceiver) {
    LogChild pipe;
    ASSERT_EQ(::pipe2(pipe.output, O_CLOEXEC), 0);
    LogChild::close_fd(pipe.output[0]);
    StdoutRestore restore;
    ASSERT_GE(restore.saved, 0);
    ASSERT_EQ(::dup2(pipe.output[1], STDOUT_FILENO), STDOUT_FILENO);
    g_shutdown.store(false);
    g_running.store(true);
    aa::wired_receiver::StdoutLog log{g_running};
    // The failure clears g_running, as one would in the window before the re-arm.
    EXPECT_FALSE(log.submit("broken"));
    ASSERT_EQ(log.finish().value(), EPIPE);
    restore.restore();
    ASSERT_FALSE(g_running.load());
    EXPECT_EQ(arm_resumed_session(&log), ResumeArm::log_failed);
    EXPECT_FALSE(g_running.load());
    // Without a failure or a signal the next session starts.
    EXPECT_EQ(arm_resumed_session(nullptr), ResumeArm::start);
    EXPECT_TRUE(g_running.load());
    g_shutdown.store(true);
    EXPECT_EQ(arm_resumed_session(nullptr), ResumeArm::shutdown);
    g_shutdown.store(false);
    g_running.store(true);
}

TEST(WiredReceiver, VideoOutletNoConsumerDropsAreNotSent) {
    ReceiverLogScope logging{g_running};
    VideoOutlet outlet{log_line};
    const std::vector<std::byte> payload{std::byte{0}, std::byte{0}, std::byte{1},
                                         std::byte{0x65}, std::byte{0x10}};
    for (int index = 0; index < 31; ++index) {
        capture_receiver_stdout();
        const auto result = outlet.on_message({{aa::protocol::ChannelRole::video, 1, {}}, payload});
        const auto log = captured_receiver_stdout();
        ASSERT_TRUE(result);
        const auto ingress_end = log.find('\n');
        ASSERT_NE(ingress_end, std::string::npos);
        EXPECT_TRUE(log.starts_with("{\"event\":\"video_ingress\",\"frame\":" +
                                    std::to_string(index + 1) + ",\"observed_ns\":"));
        const auto tail = log.substr(ingress_end + 1);
        EXPECT_EQ(outlet.dropped(), static_cast<std::uint64_t>(index) + 1U);
        if (index % 30 == 0) {
            EXPECT_EQ(tail, "{\"event\":\"video_dropped\",\"reason\":\"no_consumer\",\"count\":" +
                                std::to_string(index + 1) + "}\n" +
                                "{\"event\":\"decode_stats\",\"frame_drops\":" +
                                std::to_string(index + 1) + "}\n");
        } else {
            EXPECT_TRUE(tail.empty());
        }
    }
}

TEST(WiredReceiver, VideoOutletWaitingIdrDropsDoNotCountAsSent) {
    ReceiverLogScope logging{g_running};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    VideoOutlet outlet{log_line};
    outlet.install(std::move(pair.value().producer));
    const std::vector<std::byte> non_idr{std::byte{0}, std::byte{0}, std::byte{1},
                                         std::byte{0x41}, std::byte{0x10}};
    const std::vector<std::byte> idr{std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x65}, std::byte{0x10}};
    for (int index = 0; index < 31; ++index) {
        capture_receiver_stdout();
        const auto result = outlet.on_message({{aa::protocol::ChannelRole::video, 1, {}}, non_idr});
        const auto log = captured_receiver_stdout();
        ASSERT_TRUE(result);
        const auto ingress_end = log.find('\n');
        ASSERT_NE(ingress_end, std::string::npos);
        EXPECT_TRUE(log.starts_with("{\"event\":\"video_ingress\",\"frame\":" +
                                    std::to_string(index + 1) + ",\"observed_ns\":"));
        const auto tail = log.substr(ingress_end + 1);
        if (index % 30 == 0) {
            EXPECT_EQ(tail, "{\"event\":\"video_dropped\",\"reason\":\"waiting_idr\",\"count\":" +
                                std::to_string(index + 1) + "}\n" +
                                "{\"event\":\"decode_stats\",\"frame_drops\":" +
                                std::to_string(index + 1) + "}\n");
        } else {
            EXPECT_TRUE(tail.empty());
        }
    }
    const auto empty = pair.value().consumer.receive(Milliseconds{0});
    ASSERT_FALSE(empty);
    EXPECT_EQ(empty.error().code(), aa::ErrorCode::timeout);

    for (std::uint64_t delivered = 1; delivered <= 31; ++delivered) {
        const auto &payload = delivered == 1 ? idr : non_idr;
        capture_receiver_stdout();
        const auto result = outlet.on_message({{aa::protocol::ChannelRole::video, 1, {123}}, payload});
        const auto log = captured_receiver_stdout();
        ASSERT_TRUE(result);
        const auto ingress_end = log.find('\n');
        ASSERT_NE(ingress_end, std::string::npos);
        EXPECT_TRUE(log.starts_with("{\"event\":\"video_ingress\",\"frame\":" +
                                    std::to_string(31 + delivered) + ",\"observed_ns\":"));
        const auto after_ingress = log.substr(ingress_end + 1);
        ASSERT_TRUE(after_ingress.starts_with("{\"event\":\"video_ipc_send\","));
        const auto endpoint_end = after_ingress.find('\n');
        ASSERT_NE(endpoint_end, std::string::npos);
        const auto summary = after_ingress.substr(endpoint_end + 1);
        if (delivered % 30 == 1) {
            EXPECT_EQ(summary, "{\"event\":\"video_sent\",\"units\":" +
                               std::to_string(delivered) + "}\n" +
                               "{\"event\":\"decode_stats\",\"frame_drops\":31}\n");
        } else {
            EXPECT_TRUE(summary.empty());
        }
        const auto received = pair.value().consumer.receive(Milliseconds{500});
        ASSERT_TRUE(received);
        ASSERT_EQ(received.value(), aa::ipc::ReceiveStatus::complete);
        const auto &unit = pair.value().consumer.access_unit();
        EXPECT_EQ(unit.frame, 31 + delivered);
        EXPECT_EQ(unit.timestamp_ns, 123U);
        EXPECT_EQ(unit.idr, delivered == 1);
        EXPECT_EQ(unit.payload, (std::vector<std::uint8_t>{0, 0, 1,
                                  static_cast<std::uint8_t>(delivered == 1 ? 0x65 : 0x41), 0x10}));
    }
}

TEST(WiredReceiver, VideoOutletSendErrorsDoNotCountAsSent) {
    ReceiverLogScope logging{g_running};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    VideoOutlet outlet{log_line};
    outlet.install(std::move(pair.value().producer));
    capture_receiver_stdout();
    const auto invalid = outlet.on_message({{aa::protocol::ChannelRole::video, 1, {}}, {}});
    const auto invalid_log = captured_receiver_stdout();
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().code(), aa::ErrorCode::invalid_argument);
    EXPECT_TRUE(invalid_log.empty());

    const std::vector<std::byte> idr{std::byte{0}, std::byte{0}, std::byte{1},
                                     std::byte{0x65}, std::byte{0x10}};
    capture_receiver_stdout();
    const auto sent = outlet.on_message({{aa::protocol::ChannelRole::video, 1, {}}, idr});
    const auto sent_log = captured_receiver_stdout();
    ASSERT_TRUE(sent);
    const auto ingress_end = sent_log.find('\n');
    ASSERT_NE(ingress_end, std::string::npos);
    EXPECT_TRUE(sent_log.starts_with("{\"event\":\"video_ingress\",\"frame\":2,\"observed_ns\":"));
    const auto after_ingress = sent_log.substr(ingress_end + 1);
    ASSERT_TRUE(after_ingress.starts_with("{\"event\":\"video_ipc_send\","));
    const auto endpoint_end = after_ingress.find('\n');
    ASSERT_NE(endpoint_end, std::string::npos);
    EXPECT_EQ(after_ingress.substr(endpoint_end + 1), "{\"event\":\"video_sent\",\"units\":1}\n"
                                                       "{\"event\":\"decode_stats\",\"frame_drops\":0}\n");
    const auto received = pair.value().consumer.receive(Milliseconds{500});
    ASSERT_TRUE(received);
    ASSERT_EQ(received.value(), aa::ipc::ReceiveStatus::complete);
    EXPECT_EQ(pair.value().consumer.access_unit().frame, 2U);
}

struct ReceiverAudioExpectation {
    std::int32_t service;
    aa::protocol::ChannelRole channel;
    aa::audio::Role role;
    int wire_role;
    aa::audio::AudioFormat input;
};

const std::array receiver_audio_expectations{
    ReceiverAudioExpectation{100, aa::protocol::ChannelRole::media_audio, aa::audio::Role::media,
                             media_wire::AUDIO_STREAM_MEDIA, {48000, 2, 16}},
    ReceiverAudioExpectation{101, aa::protocol::ChannelRole::guidance_audio, aa::audio::Role::guidance,
                             media_wire::AUDIO_STREAM_GUIDANCE, {16000, 1, 16}},
    ReceiverAudioExpectation{102, aa::protocol::ChannelRole::system_audio, aa::audio::Role::system,
                             media_wire::AUDIO_STREAM_SYSTEM_AUDIO, {16000, 1, 16}},
    ReceiverAudioExpectation{103, aa::protocol::ChannelRole::speech_audio, aa::audio::Role::speech,
                             media_wire::AUDIO_STREAM_TELEPHONY, {16000, 1, 16}},
};

TEST(WiredReceiver, ProductionAudioProfilesMatchWireAndRouterInputs) {
    const auto services = service_descriptors(aa::input::CapabilityDescriptor::bench_defaults());
    const auto encoded = aa::protocol::encode(aa::protocol::ServiceDiscoveryResponse{services});
    ASSERT_TRUE(encoded.has_value());
    ASSERT_GE(encoded.value().size(), 2U);
    aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
    ASSERT_TRUE(wire.ParseFromArray(encoded.value().data() + 2,
                                   static_cast<int>(encoded.value().size() - 2)));
    const auto decoded = aa::protocol::decode_service_discovery_response(encoded.value());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().services, services);
    ASSERT_EQ(wire.channels_size(), 7);
    const auto router = pcm_router_config();
    EXPECT_EQ(router.output_format, (aa::audio::AudioFormat{48000, 2, 16}));
    EXPECT_TRUE(router.on_write_completed);
    for (const auto &expected : receiver_audio_expectations) {
        if (expected.channel == aa::protocol::ChannelRole::speech_audio) { continue; }
        SCOPED_TRACE(expected.service);
        const auto entry = std::find_if(wire.channels().begin(), wire.channels().end(),
            [&](const auto &channel) { return channel.id() == expected.service; });
        ASSERT_NE(entry, wire.channels().end());
        ASSERT_TRUE(entry->has_media_sink_service());
        const auto &media = entry->media_sink_service();
        EXPECT_EQ(media.audio_type(), expected.wire_role);
        EXPECT_EQ(media.available_type(),
                  aap_protobuf::service::media::shared::message::MEDIA_CODEC_AUDIO_PCM);
        ASSERT_EQ(media.audio_configs_size(), 1);
        const auto &profile = media.audio_configs(0);
        EXPECT_EQ(profile.sampling_rate(), expected.input.sample_rate_hz);
        EXPECT_EQ(profile.number_of_bits(), expected.input.bits_per_sample);
        EXPECT_EQ(profile.number_of_channels(), expected.input.channels);
        const auto &input = router.roles[aa::audio::role_index(expected.role)];
        EXPECT_EQ(input.codec, aa::audio::Codec::pcm);
        EXPECT_EQ(input.input_format, expected.input);
        EXPECT_EQ(input.input_format.sample_rate_hz, profile.sampling_rate());
        EXPECT_EQ(input.input_format.bits_per_sample, profile.number_of_bits());
        EXPECT_EQ(input.input_format.channels, profile.number_of_channels());
        const auto descriptor = std::find_if(decoded.value().services.begin(),
            decoded.value().services.end(),
            [&](const auto &service) { return service.id.value == expected.service; });
        ASSERT_NE(descriptor, decoded.value().services.end());
        EXPECT_EQ(descriptor->role, expected.channel);
    }
    const auto mic = std::find_if(wire.channels().begin(), wire.channels().end(),
        [](const auto &entry) { return entry.id() == 106; });
    ASSERT_NE(mic, wire.channels().end());
    ASSERT_TRUE(mic->has_media_source_service());
    const auto &source = mic->media_source_service();
    EXPECT_EQ(source.available_type(),
              aap_protobuf::service::media::shared::message::MEDIA_CODEC_AUDIO_PCM);
    EXPECT_TRUE(source.has_available_while_in_call());
    EXPECT_FALSE(source.available_while_in_call());
    ASSERT_TRUE(source.has_audio_config());
    EXPECT_EQ(source.audio_config().sampling_rate(), 16000u);
    EXPECT_EQ(source.audio_config().number_of_bits(), 16u);
    EXPECT_EQ(source.audio_config().number_of_channels(), 1u);
    for (const auto &entry : wire.channels()) { EXPECT_NE(entry.id(), 103); }
}

class ReceiverProfileSink final : public aa::audio::detail::ObservedAudioSink {
  public:
    aa::audio::AudioFormat format{};
    std::size_t writes{};
    std::vector<std::byte> pcm;
    aa::core::Result<void> write(const aa::audio::MixedChunk &chunk) override {
        ++writes;
        format = chunk.format;
        pcm.insert(pcm.end(), chunk.pcm.begin(), chunk.pcm.end());
        return {};
    }
    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    aa::audio::RenderBarrierStats render_stats() const override { return {}; }
};

TEST(WiredReceiver, ProductionAvRegistrationNegotiatesEncryptedMediaWithoutSetupPcm) {
    ReceiverLogScope logging{g_running};
    namespace p = aa::protocol;
    namespace tr = aa::transport;
    aa::session::test::MapTrustStore trust;
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    const ReceiverProfileSink *observed = nullptr;
    ConcreteAudioRenderWorker audio{pcm_router_config(), [&](const auto &config) {
        auto output = std::make_unique<ReceiverProfileSink>();
        observed = output.get();
        return aa::audio::detail::open_router_with_sink_for_test(config, std::move(output));
    }};
    ASSERT_TRUE(audio.ready());
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    VideoOutlet video{log_line};
    video.install(std::move(pair.value().producer));
    aa::app::WiredSession session{{trust, clock, diagnostics}};
    ASSERT_TRUE(session.configure(service_descriptors(aa::input::CapabilityDescriptor::bench_defaults())));
    ASSERT_TRUE(register_av_sinks(session, video, audio));
    session.attach_transport(&transport);
    auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
    auto *cipher = owned.get();
    session.attach_cipher(std::move(owned));
    wiredtest::walk_auth(session, transport);
    ASSERT_TRUE(session.authenticated());
    ASSERT_TRUE(session.announce_services());
    const auto receive = [&](std::uint8_t channel, std::vector<std::byte> payload) {
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) { return aa::core::Result<bool>{frames.error()}; }
        for (auto &frame : frames.value()) { transport.push_inbound(std::move(frame)); }
        return session.poll_transport();
    };
    const auto reply = [&](std::uint8_t channel, const std::vector<std::byte> &expected) {
        const auto frame = tr::decode_frame(transport.last_sent());
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame.value().header.channel, channel);
        EXPECT_EQ(frame.value().header.kind, tr::MessageKind::specific);
        EXPECT_EQ(frame.value().header.encryption, tr::Encryption::encrypted);
        const auto payload = cipher->open(frame.value().payload);
        ASSERT_TRUE(payload);
        EXPECT_EQ(payload.value(), expected);
    };
    for (const std::uint8_t channel : {std::uint8_t{100}, std::uint8_t{101}, std::uint8_t{102}}) {
        const auto before = transport.sent_count();
        ASSERT_TRUE(receive(channel, {std::byte{0x80}, std::byte{0}, std::byte{8}, std::byte{1}}));
        EXPECT_EQ(transport.sent_count(), before + 1);
        EXPECT_TRUE(observed->pcm.empty()) << "Setup reached the production PCM router";
        EXPECT_EQ(observed->writes, 0U);
        reply(channel, p::encode_av_sink_ready().value());
    }
    ASSERT_TRUE(receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    reply(99, p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value());
    ASSERT_TRUE(receive(99, p::encode(p::AvSinkStart{-7, 0}).value()));
    auto config = std::vector<std::byte>{std::byte{0}, std::byte{1}, std::byte{0},
        std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0x67}, std::byte{0x42}};
    ASSERT_TRUE(receive(99, config));
    reply(99, p::encode_av_sink_ack(-7).value());
    const auto empty = pair.value().consumer.receive(Milliseconds{0});
    ASSERT_FALSE(empty);
    EXPECT_EQ(empty.error().code(), aa::ErrorCode::timeout);
    std::vector<std::byte> data(10, std::byte{0x55});
    data[0] = data[1] = std::byte{0};
    data.insert(data.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    clock.set(aa::core::Nanoseconds{987654});
    ASSERT_TRUE(receive(99, data));
    reply(99, p::encode_av_sink_ack(-7).value());
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    const auto &unit = pair.value().consumer.access_unit();
    EXPECT_EQ(unit.timestamp_ns, 987654U);
    std::vector<std::uint8_t> expected;
    for (auto it = config.begin() + 2; it != config.end(); ++it) {
        expected.push_back(std::to_integer<std::uint8_t>(*it));
    }
    for (const auto byte : wiredtest::kVideoIdr) { expected.push_back(std::to_integer<std::uint8_t>(byte)); }
    EXPECT_EQ(unit.payload, expected);
    EXPECT_TRUE(unit.idr);
    ASSERT_TRUE(receive(100, p::encode(p::AvSinkStart{0, 0}).value()));
    data.resize(10);
    const auto pcm = wiredtest::pcm_unit();
    data.insert(data.end(), pcm.begin(), pcm.end());
    ASSERT_TRUE(receive(100, data));
    const auto completion = audio.take_completion(std::chrono::steady_clock::now() +
                                                 std::chrono::seconds{2});
    ASSERT_TRUE(completion);
    ASSERT_TRUE(session.complete_av_delivery(*completion, {}));
    reply(100, p::encode_av_sink_ack(0).value());
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_EQ(observed->pcm, pcm);
    EXPECT_EQ(observed->writes, 1U);
    ASSERT_TRUE(receive(0, p::encode(p::PingRequest{42, {}}).value()));
    EXPECT_EQ(session.pings_answered(), 1U);
}

TEST(WiredReceiver, ProductionAudioInputsRouteTo48kStereoAndKeepCompletionCallback) {
    ReceiverLogScope logging{g_running};
    for (const auto &expected : receiver_audio_expectations) {
        SCOPED_TRACE(expected.service);
        std::mutex completion_mutex;
        std::condition_variable completion_cv;
        bool completion_published = false;
        auto config = pcm_router_config();
        config.on_write_completed = [&, publish = config.on_write_completed](const auto &value) {
            publish(value);
            const std::lock_guard lock(completion_mutex);
            completion_published = true;
            completion_cv.notify_all();
        };
        const ReceiverProfileSink *observed = nullptr;
        ConcreteAudioRenderWorker sink{config, [&](const auto &router_config) {
            auto output = std::make_unique<ReceiverProfileSink>();
            observed = output.get();
            return aa::audio::detail::open_router_with_sink_for_test(router_config, std::move(output));
        }};
        ASSERT_TRUE(sink.ready());
        const std::size_t frames = expected.input.sample_rate_hz / 50U;
        const std::vector<std::byte> pcm(frames * expected.input.channels * sizeof(std::int16_t),
                                         std::byte{0x10});
        capture_receiver_stdout();
        const auto result = sink.submit({{expected.channel, 1, {}}, pcm},
                                         {expected.channel, 0, 1, 1});
        if (expected.channel == aa::protocol::ChannelRole::speech_audio) {
            (void)captured_receiver_stdout();
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(), aa::ErrorCode::invalid_argument);
            EXPECT_FALSE(sink.outstanding());
            continue;
        }
        EXPECT_TRUE(sink.take_completion(std::chrono::steady_clock::now() +
                                         std::chrono::seconds{2}));
        ASSERT_TRUE(sink.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        bool published;
        {
            std::unique_lock lock(completion_mutex);
            published = completion_cv.wait_for(lock, std::chrono::seconds{2}, [&] { return completion_published; });
        }
        const auto log = captured_receiver_stdout();
        ASSERT_TRUE(published);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(observed->format, (aa::audio::AudioFormat{48000, 2, 16}));
        // Resampling may retain a filter tail; require the 3x rate expansion,
        // allowing that bounded tail rather than assuming one exact chunk size.
        if (expected.input.channels == 1) {
            EXPECT_GT(observed->pcm.size(), frames * 2U * 2U * sizeof(std::int16_t));
            EXPECT_LE(observed->pcm.size(), frames * 3U * 2U * sizeof(std::int16_t));
        } else {
            EXPECT_EQ(observed->pcm.size(), pcm.size());
        }
        ASSERT_FALSE(observed->pcm.empty());
        ASSERT_EQ(observed->pcm.size() % 4U, 0U);
        EXPECT_TRUE(std::any_of(observed->pcm.begin(), observed->pcm.end(),
                               [](std::byte value) { return value != std::byte{0}; }));
        for (std::size_t offset = 0; offset < observed->pcm.size(); offset += 4U) {
            EXPECT_EQ(observed->pcm[offset], observed->pcm[offset + 2U]);
            EXPECT_EQ(observed->pcm[offset + 1U], observed->pcm[offset + 3U]);
        }
        EXPECT_NE(log.find("\"event\":\"audio_write_completed\""), std::string::npos);
        EXPECT_NE(log.find("\"scheduled_end_ns\":"), std::string::npos);
    }
}

std::atomic<int> runtime_connects{0};
std::atomic<int> runtime_ciphers{0};
std::atomic<int> runtime_sends{0};
bool runtime_recovers = false;
int runtime_wait_on_open_attempt = 0;
int runtime_fake_usb_from_attempt = 0;
std::mutex runtime_open_wait_mutex;
std::condition_variable runtime_open_wait_cv;
std::atomic<bool> runtime_open_wait_started{false};
std::atomic<bool> runtime_open_wait_cancelled{false};
std::chrono::milliseconds runtime_reenumeration_delay{0};
std::chrono::steady_clock::time_point runtime_link_lost_at;
bool runtime_quiet = false;
aa::ErrorCode runtime_drop_code = aa::ErrorCode::transport_closed; // how the first link is lost
// Every open attempt gets a fresh link (resumed sessions, #240 review P2-1).
bool runtime_links_every_attempt = false;
std::atomic<bool> runtime_waiting{false};
std::atomic<bool> runtime_closed{false};
std::mutex runtime_owner_mutex;
std::thread::id runtime_io_owner;
aa::trust::PhoneIdentity runtime_phone;
// When set, reconnects (attempt >= 4) admit this phone instead (#137 swap test).
aa::trust::PhoneIdentity runtime_reconnect_phone;
bool runtime_real_admission = false;
bool runtime_fail_before_admission = false;
bool runtime_send_audio = false;
bool runtime_send_video = false;
std::optional<int> runtime_fail_video_focus_send;
std::atomic<int> runtime_video_focus_sends{0};
std::atomic<int> runtime_video_native_sends{0};
// Extra receiver arguments and the discovery response the receiver put on the
// (synthetic) wire, for tests that prove a command-line value reaches the phone.
std::vector<std::string> runtime_extra_args;
std::mutex runtime_discovery_mutex;
std::vector<std::vector<std::byte>> runtime_discovery_payloads;
// Every media READY (0x8003) the receiver sent, with its channel (#330).
std::vector<std::pair<std::uint8_t, std::vector<std::byte>>> runtime_ready_payloads;
std::size_t runtime_audio_bytes = 0;
bool runtime_ack_send_failure = false;
std::atomic<int> runtime_audio_ack_attempts{0};
std::atomic<int> runtime_polls{0};
std::function<void()> runtime_on_poll;
std::function<std::unique_ptr<aa::audio::detail::ObservedAudioSink>()> runtime_sink_override;
std::function<aa::audio::detail::SinkOpenOutcome(const aa::audio::detail::SinkOpenRequest &)>
    runtime_sink_request_override;
std::shared_ptr<aa::test::usb_aoa::LinkState> admission_state;

// Absolute production deadlines, not an unlimited source driven by admission ACKs.
// Owner-thread-only state; the sink has its own synchronized RenderGate below.
struct CadencedPcmSource {
    using Clock = std::chrono::steady_clock;
    bool burst = false;
    std::size_t chunks = 8;
    Clock::time_point epoch{};
    std::vector<std::int64_t> arrivals;
    std::vector<std::int64_t> acks;
    std::vector<std::size_t> held_chunks; // Due chunk indices held for credit.
    // HU09's phone sent past max_unacked=1 after waiting ~470 ms for an ACK.
    std::optional<std::chrono::milliseconds> unacked_send_after;
    std::size_t unacked_sends = 0;
    std::int64_t elapsed_ns() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - epoch).count();
    }
    Clock::time_point due() const {
        return epoch + std::chrono::nanoseconds{burst ? 0 :
            static_cast<std::int64_t>(arrivals.size()) * 8192 * 1'000'000'000LL / 192000};
    }
};
CadencedPcmSource *runtime_pcm_source = nullptr;

class RuntimeTransport final : public aa::transport::Transport {
  public:
    explicit RuntimeTransport(bool drops) : drops_(drops) {
        frames_.push_back(wiredtest::control_frame(
            aa::protocol::encode(aa::protocol::VersionResponse{1, 6, 0}).value()));
        frames_.push_back(wiredtest::control_frame(
            aa::protocol::encode(aa::protocol::EncapsulatedSsl{{std::byte{1}}}).value()));
        if (runtime_send_audio || runtime_send_video) { frames_.push_back(wiredtest::discovery_request_frame()); }
        frames_.push_back(wiredtest::open_request_frame(99));
        if (runtime_send_audio) {
            wiredtest::FakeHandshakeCipher cipher;
            (void)cipher.step_handshake();
            (void)cipher.step_handshake();
            std::vector<std::byte> data(10, std::byte{0});
            const auto pcm = runtime_audio_bytes == 0 ? wiredtest::pcm_unit()
                : std::vector<std::byte>(runtime_audio_bytes, std::byte{1});
            data.insert(data.end(), pcm.begin(), pcm.end());
            for (auto payload : {aa::protocol::encode(aa::protocol::AvSinkSetup{
                                      aa::protocol::AvSinkCodec::pcm}).value(),
                                  aa::protocol::encode(aa::protocol::AvSinkStart{-17, 0}).value(), data}) {
                if (runtime_pcm_source && payload == data) { continue; }
                auto encoded = aa::transport::encode_message(
                    {100, aa::transport::MessageKind::specific, std::move(payload)},
                    aa::transport::Encryption::encrypted, &cipher);
                for (auto &frame : encoded.value()) { frames_.push_back(std::move(frame)); }
            }
        }
        if (runtime_send_video) {
            wiredtest::FakeHandshakeCipher cipher;
            (void)cipher.step_handshake();
            (void)cipher.step_handshake();
            for (auto payload : {aa::protocol::encode(aa::protocol::AvSinkSetup{
                                      aa::protocol::AvSinkCodec::h264}).value(),
                                  aa::protocol::encode(aa::protocol::AvSinkStart{1, 0}).value()}) {
                auto encoded = aa::transport::encode_message(
                    {99, aa::transport::MessageKind::specific, std::move(payload)},
                    aa::transport::Encryption::encrypted, &cipher);
                for (auto &frame : encoded.value()) { frames_.push_back(std::move(frame)); }
            }
        }
    }
    aa::transport::Kind kind() const noexcept override { return aa::transport::Kind::usb_aoa; }
    aa::core::Result<void> open(aa::core::CancellationToken token) override {
        if (shutdown_observation) {
            shutdown_observation->io();
        }
        token_ = token;
        return {};
    }
    aa::core::Result<void> send(std::span<const std::byte> bytes) override {
        ++runtime_sends;
        if (const auto frame = aa::transport::decode_frame(bytes);
            frame && frame.value().header.channel != 0 &&
            frame.value().header.encryption == aa::transport::Encryption::encrypted) {
            std::vector<std::byte> plain;
            for (auto byte : frame.value().payload) {
                plain.push_back(static_cast<std::byte>(~std::to_integer<unsigned char>(byte)));
            }
            if (plain.size() >= 2 && plain[0] == std::byte{0x80} && plain[1] == std::byte{0x03}) {
                const std::lock_guard lock(runtime_discovery_mutex);
                runtime_ready_payloads.emplace_back(frame.value().header.channel, std::move(plain));
            }
        }
        if (const auto frame = aa::transport::decode_frame(bytes);
            frame && frame.value().header.channel == 0) {
            std::vector<std::byte> plain;
            for (auto byte : frame.value().payload) {
                plain.push_back(frame.value().header.encryption == aa::transport::Encryption::encrypted
                    ? static_cast<std::byte>(~std::to_integer<unsigned char>(byte)) : byte);
            }
            if (plain.size() > 2 && plain[0] == std::byte{0x00} && plain[1] == std::byte{0x06}) {
                const std::lock_guard lock(runtime_discovery_mutex);
                runtime_discovery_payloads.push_back(std::move(plain));
            }
        }
        if (runtime_send_audio) {
            const auto frame = aa::transport::decode_frame(bytes);
            if (frame && frame.value().header.channel == 100 &&
                frame.value().header.encryption == aa::transport::Encryption::encrypted) {
                std::vector<std::byte> plain;
                for (auto byte : frame.value().payload) {
                    plain.push_back(static_cast<std::byte>(~std::to_integer<unsigned char>(byte)));
                }
                if (plain == aa::protocol::encode_av_sink_ack(-17).value()) {
                    ++runtime_audio_ack_attempts;
                    if (runtime_pcm_source) {
                        runtime_pcm_source->acks.push_back(runtime_pcm_source->elapsed_ns());
                    }
                    if (runtime_ack_send_failure) { return aa::Error{aa::ErrorCode::transport_io}; }
                }
            }
        }
        if (runtime_send_video) {
            const auto frame = aa::transport::decode_frame(bytes);
            if (frame && frame.value().header.channel == 99 &&
                frame.value().header.encryption == aa::transport::Encryption::encrypted) {
                std::vector<std::byte> plain;
                for (auto byte : frame.value().payload) {
                    plain.push_back(static_cast<std::byte>(~std::to_integer<unsigned char>(byte)));
                }
                const auto native_msg = aa::protocol::encode(aa::protocol::VideoFocusNotification{
                    aa::protocol::VideoFocusMode::native, true}).value();
                const auto proj_msg = aa::protocol::encode(aa::protocol::VideoFocusNotification{
                    aa::protocol::VideoFocusMode::projected, true}).value();
                if (plain == native_msg || plain == proj_msg) {
                    const int idx = ++runtime_video_focus_sends;
                    if (runtime_fail_video_focus_send && idx == *runtime_fail_video_focus_send) {
                        return aa::Error{aa::ErrorCode::transport_io};
                    }
                    if (plain == native_msg) {
                        ++runtime_video_native_sends;
                    }
                }
            }
        }
        if (shutdown_observation) {
            shutdown_observation->io();
            // Pings use plain framing. Match the complete valid response, not
            // merely an arbitrary send during startup.
            const auto reply = wiredtest::control_frame(
                aa::protocol::encode(aa::protocol::PingResponse{1, {}}).value());
            if (std::equal(bytes.begin(), bytes.end(), reply.begin(), reply.end())) {
                const std::lock_guard lock(shutdown_observation->state);
                ++shutdown_observation->replies;
            }
        }
        return {};
    }
    void set_io_checkpoint(std::function<void()> checkpoint) override {
        checkpoint_ = std::move(checkpoint);
    }
    aa::core::Result<std::vector<std::byte>> receive() override {
        if (shutdown_observation) {
            shutdown_observation->io();
        }
        {
            const std::lock_guard lock(runtime_owner_mutex);
            runtime_io_owner = std::this_thread::get_id();
        }
        if (checkpoint_) {
            checkpoint_();
        }
        if (next_ < frames_.size()) {
            return frames_[next_++];
        }
        if (shutdown_observation) {
            std::unique_lock lock(shutdown_observation->state);
            if (shutdown_observation->pings == 3) {
                shutdown_observation->receive_held = true;
                shutdown_observation->record("receive-held");
                (void)shutdown_observation->wait(lock, [&] {
                    return shutdown_observation->release_receive;
                });
                ++shutdown_observation->final_receives;
                shutdown_observation->record("final-receive");
            }
            ++shutdown_observation->pings;
            return wiredtest::encrypted_control_frame(
                aa::protocol::encode(aa::protocol::PingRequest{1, {}}).value());
        }
        if (drops_ && !runtime_quiet) {
            return aa::Error{runtime_drop_code};
        }
        while (runtime_pcm_source && runtime_pcm_source->arrivals.size() < runtime_pcm_source->chunks) {
            if (checkpoint_) { checkpoint_(); }
            auto polled = poll_receive(std::chrono::steady_clock::now() + std::chrono::milliseconds{5});
            if (!polled) { return polled.error(); }
            if (polled.value()) { return std::move(*polled.value()); }
        }
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        runtime_waiting.store(true);
        while (!token_.stop_requested()) {
            lock.unlock();
            if (checkpoint_) {
                checkpoint_();
            }
            lock.lock();
            if (token_.stop_requested()) {
                break;
            }
            cv.wait_for(lock, token_, std::chrono::milliseconds{20}, [] { return false; });
        }
        close();
        return aa::Error{aa::ErrorCode::cancelled};
    }
    aa::core::Result<std::optional<std::vector<std::byte>>>
    poll_receive(aa::core::Deadline::Clock::time_point until) override {
        ++runtime_polls;
        if (runtime_on_poll) { runtime_on_poll(); }
        if (next_ < frames_.size() || (drops_ && !runtime_quiet)) {
            auto frame = receive();
            if (!frame) { return frame.error(); }
            return std::optional{std::move(frame).value()};
        }
        if (runtime_pcm_source && runtime_pcm_source->arrivals.size() < runtime_pcm_source->chunks) {
            auto &source = *runtime_pcm_source;
            if (source.epoch == CadencedPcmSource::Clock::time_point{}) {
                source.epoch = CadencedPcmSource::Clock::now();
            }
            std::mutex mutex;
            std::condition_variable_any cv;
            std::unique_lock lock(mutex);
            const bool credited = source.acks.size() == source.arrivals.size();
            cv.wait_until(lock, token_, credited ? std::min(until, source.due()) : until,
                          [] { return false; });
            if (token_.stop_requested()) { return aa::Error{aa::ErrorCode::cancelled}; }
            if (CadencedPcmSource::Clock::now() < source.due()) {
                return std::optional<std::vector<std::byte>>{};
            }
            // A conforming max_unacked=1 phone holds a due chunk until credited.
            if (!credited) {
                if (source.held_chunks.empty() || source.held_chunks.back() != source.arrivals.size()) {
                    source.held_chunks.push_back(source.arrivals.size());
                }
                if (!source.unacked_send_after ||
                    CadencedPcmSource::Clock::now() < source.due() + *source.unacked_send_after) {
                    return std::optional<std::vector<std::byte>>{};
                }
                ++source.unacked_sends;
            }
            std::vector<std::byte> data(10 + 8192, std::byte{0});
            wiredtest::FakeHandshakeCipher cipher;
            (void)cipher.step_handshake();
            (void)cipher.step_handshake();
            auto frames = aa::transport::encode_message(
                {100, aa::transport::MessageKind::specific, std::move(data)},
                aa::transport::Encryption::encrypted, &cipher);
            if (!frames) { return frames.error(); }
            if (frames.value().size() != 1) { return aa::Error{aa::ErrorCode::invalid_argument}; }
            source.arrivals.push_back(source.elapsed_ns());
            return std::optional{std::move(frames.value().front())};
        }
        if (checkpoint_) { checkpoint_(); }
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_until(lock, token_, until, [] { return false; });
        if (token_.stop_requested()) { return aa::Error{aa::ErrorCode::cancelled}; }
        return std::optional<std::vector<std::byte>>{};
    }
    void close() noexcept override {
        if (shutdown_observation) {
            shutdown_observation->cleanup_close();
        }
        runtime_closed.store(true);
    }
  private:
    bool drops_;
    std::size_t next_{};
    aa::core::CancellationToken token_;
    std::function<void()> checkpoint_;
    std::vector<std::vector<std::byte>> frames_;
};

// Phone-side double for the required-video-consumer admission regressions: a
// test-pushed frame queue the owner may only consume once the admission gate
// has opened, plus an exact record of every upstream frame the receiver sent.
// An exhausted queue blocks (like the quiet runtime link), never reports
// transport_closed, so a gated run cannot enter the reconnect loop and mask
// an ordering failure.
struct AdmissionState final {
    std::mutex mutex;
    std::condition_variable_any cv;
    std::vector<std::vector<std::byte>> inbound;
    std::vector<std::vector<std::byte>> sent;
    std::size_t served = 0;
    bool created = false;
    bool closed = false;
    aa::ErrorCode closed_code = aa::ErrorCode::transport_closed;
    // False: the owner thread stays inside the wait for input (no checkpoint,
    // no poll return), so held video can leave only through the outlet's timer.
    bool checkpoints = true;
    bool fail_next_send = false;
};

class AdmissionTransport final : public aa::transport::Transport {
  public:
    explicit AdmissionTransport(std::shared_ptr<AdmissionState> state) : state_(std::move(state)) {}
    aa::transport::Kind kind() const noexcept override { return aa::transport::Kind::usb_aoa; }
    aa::core::Result<void> open(aa::core::CancellationToken token) override {
        token_ = token;
        return {};
    }
    aa::core::Result<void> send(std::span<const std::byte> bytes) override {
        std::lock_guard lock(state_->mutex);
        if (std::exchange(state_->fail_next_send, false)) {
            // A write timeout need not wake an idle read by itself.
            return aa::Error{aa::ErrorCode::timeout};
        }
        state_->sent.emplace_back(bytes.begin(), bytes.end());
        state_->cv.notify_all();
        return {};
    }
    void set_io_checkpoint(std::function<void()> checkpoint) override {
        checkpoint_ = std::move(checkpoint);
    }
    aa::core::Result<std::vector<std::byte>> receive() override {
        std::unique_lock lock(state_->mutex);
        for (;;) {
            if (state_->closed) {
                return aa::Error{state_->closed_code};
            }
            if (state_->served < state_->inbound.size()) {
                auto frame = state_->inbound[state_->served];
                ++state_->served;
                lock.unlock();
                state_->cv.notify_all();
                return frame;
            }
            if (checkpoint_ && state_->checkpoints) {
                lock.unlock();
                checkpoint_();
                lock.lock();
            }
            state_->cv.wait_for(lock, token_, std::chrono::milliseconds{20}, [] { return false; });
            if (token_.stop_requested()) {
                return aa::Error{aa::ErrorCode::cancelled};
            }
        }
    }
    // Used while video is held or audio is outstanding, as by the USB transport.
    aa::core::Result<std::optional<std::vector<std::byte>>>
    poll_receive(aa::core::Deadline::Clock::time_point until) override {
        std::unique_lock lock(state_->mutex);
        for (;;) {
            if (state_->closed) { return aa::Error{state_->closed_code}; }
            if (token_.stop_requested()) { return aa::Error{aa::ErrorCode::cancelled}; }
            if (state_->served < state_->inbound.size()) {
                auto frame = state_->inbound[state_->served];
                ++state_->served;
                lock.unlock();
                state_->cv.notify_all();
                return std::optional{std::move(frame)};
            }
            if (state_->checkpoints && aa::core::Deadline::Clock::now() >= until) {
                return std::optional<std::vector<std::byte>>{};
            }
            state_->cv.wait_for(lock, token_, std::chrono::milliseconds{2}, [] { return false; });
        }
    }
    void close() noexcept override {
        std::lock_guard lock(state_->mutex);
        state_->closed = true;
        state_->cv.notify_all();
    }
  private:
    std::shared_ptr<AdmissionState> state_;
    aa::core::CancellationToken token_;
    std::function<void()> checkpoint_;
};

std::shared_ptr<AdmissionState> admission_link_state;
}

// Redirect only the adapter's dlopen in the fake USB recovery case. AASDK
// still links its usual libusb dependency at process startup.
extern "C" void *__real_dlopen(const char *filename, int flags);
extern "C" void *__wrap_dlopen(const char *filename, int flags) {
    if (runtime_fake_usb_from_attempt > 0 && filename &&
        (std::strcmp(filename, "libusb-1.0.so.0") == 0 ||
         std::strcmp(filename, "libusb-1.0.so") == 0)) {
        return __real_dlopen(AA_FAKE_LIBUSB_PATH, flags);
    }
    return __real_dlopen(filename, flags);
}

// Link-time seams keep the real CLI/thread loop under test without USB or audio hardware.
aa::core::Result<aa::app::WiredLink>
real_open_link(const aa::transport::UsbDeviceSelector &, const aa::transport::AoaAccessoryInfo &,
               const aa::trust::TrustStore &, const aa::core::Deadline &,
               aa::trust::WiredIdentity *, aa::transport::AoaRecovery *)
    asm("__real__ZN2aa3app15open_wired_linkERKNS_9transport17UsbDeviceSelectorERKNS1_16AoaAccessoryInfoERKNS_5trust10TrustStoreERKNS_4core8DeadlineEPNS8_13WiredIdentityEPNS1_11AoaRecoveryE");
aa::core::Result<aa::app::WiredLink>
runtime_open_link(const aa::transport::UsbDeviceSelector &, const aa::transport::AoaAccessoryInfo &,
                  const aa::trust::TrustStore &, const aa::core::Deadline &,
                  aa::trust::WiredIdentity *, aa::transport::AoaRecovery *)
    asm("__wrap__ZN2aa3app15open_wired_linkERKNS_9transport17UsbDeviceSelectorERKNS1_16AoaAccessoryInfoERKNS_5trust10TrustStoreERKNS_4core8DeadlineEPNS8_13WiredIdentityEPNS1_11AoaRecoveryE");
aa::core::Result<aa::app::WiredLink>
runtime_open_link(const aa::transport::UsbDeviceSelector &selector,
                  const aa::transport::AoaAccessoryInfo &info,
                  const aa::trust::TrustStore &store, const aa::core::Deadline &deadline,
                  aa::trust::WiredIdentity *attempted_identity,
                  aa::transport::AoaRecovery *recovery) {
    const int attempt = ++runtime_connects;
    if (runtime_real_admission ||
        (runtime_fake_usb_from_attempt > 0 && attempt >= runtime_fake_usb_from_attempt)) {
        return real_open_link(selector, info, store, deadline, attempted_identity, recovery);
    }
    if (admission_link_state) {
        if (attempt != 1) {
            return aa::Error{aa::ErrorCode::transport_unavailable};
        }
        auto transport = std::make_unique<AdmissionTransport>(admission_link_state);
        {
            const std::lock_guard lock(admission_link_state->mutex);
            admission_link_state->created = true;
        }
        admission_link_state->cv.notify_all();
        return aa::app::WiredLink{std::move(transport), runtime_phone};
    }
    if (attempt == 2) {
        runtime_link_lost_at = std::chrono::steady_clock::now();
    }
    if (attempt == runtime_wait_on_open_attempt) {
        if (attempt > 1) {
            EXPECT_LE(deadline.until - aa::core::Deadline::Clock::now(), std::chrono::seconds{1});
        }
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        {
            const std::lock_guard open_lock(runtime_open_wait_mutex);
            runtime_open_wait_started.store(true);
        }
        runtime_open_wait_cv.notify_all();
        cv.wait_until(lock, deadline.cancellation, deadline.until, [] { return false; });
        const bool cancelled = deadline.cancellation.stop_requested();
        runtime_open_wait_cancelled.store(cancelled);
        return aa::Error{cancelled ? aa::ErrorCode::cancelled : aa::ErrorCode::timeout};
    }
    if (attempt == 1 || runtime_links_every_attempt ||
        (runtime_recovers && attempt >= 4 &&
         std::chrono::steady_clock::now() - runtime_link_lost_at >= runtime_reenumeration_delay)) {
        const auto &phone = attempt >= 4 && !runtime_reconnect_phone.key.empty()
                                ? runtime_reconnect_phone : runtime_phone;
        return aa::app::WiredLink{std::make_unique<RuntimeTransport>(attempt == 1), phone};
    }
    return aa::Error{aa::ErrorCode::transport_unavailable};
}

aa::core::Result<std::unique_ptr<aa::transport::usb_adapter::AoaLinkFactory>>
real_link_factory() asm("__real__ZN2aa9transport11usb_adapter24make_libusb_link_factoryEv");
aa::core::Result<std::unique_ptr<aa::transport::usb_adapter::AoaLinkFactory>>
runtime_link_factory() asm("__wrap__ZN2aa9transport11usb_adapter24make_libusb_link_factoryEv");
aa::core::Result<std::unique_ptr<aa::transport::usb_adapter::AoaLinkFactory>>
runtime_link_factory() {
    if (!runtime_real_admission) {
        return real_link_factory();
    }
    auto factory = std::make_unique<aa::test::usb_aoa::FakeLinkFactory>(admission_state);
    factory->phone.serial = "SECOND-PRIVATE-USB";
    factory->accessory.serial = "SECOND-PRIVATE-AOA";
    factory->fail_switch = runtime_fail_before_admission;
    return std::unique_ptr<aa::transport::usb_adapter::AoaLinkFactory>{std::move(factory)};
}

std::unique_ptr<aa::transport::HandshakingCipher>
runtime_cipher(const std::function<bool()> &)
    asm("__wrap__ZN2aa9transport28make_client_handshake_cipherERKSt8functionIFbvEE");
std::unique_ptr<aa::transport::HandshakingCipher>
runtime_cipher(const std::function<bool()> &) {
    ++runtime_ciphers;
    return std::make_unique<wiredtest::FakeHandshakeCipher>();
}

aa::audio::detail::SinkOpenOutcome
runtime_sink(const aa::audio::detail::SinkOpenRequest &)
    asm("__wrap__ZN2aa5audio6detail17open_default_sinkERKNS1_15SinkOpenRequestE");
aa::audio::detail::SinkOpenOutcome
real_runtime_sink(const aa::audio::detail::SinkOpenRequest &)
    asm("__real__ZN2aa5audio6detail17open_default_sinkERKNS1_15SinkOpenRequestE");
aa::audio::detail::SinkOpenOutcome
runtime_sink(const aa::audio::detail::SinkOpenRequest &request) {
    if (runtime_sink_request_override) { return runtime_sink_request_override(request); }
    if (runtime_sink_override) { return {runtime_sink_override(), {}}; }
    return {std::make_unique<wiredtest::RecordingObservedSink>(
                std::make_shared<wiredtest::AudioObs>()), {}};
}

namespace {
struct AdmissionResult {
    int status{};
    bool watchdog_fired = false;
    int connects = -1;
    int ciphers = -1;
    int switches = -1;
    int claims = -1;
    std::string expected_label;
    std::string expected_port;
    std::string output;
};

AdmissionResult run_admission_child(bool pre_admission_failure) {
    if (const char *child_root = std::getenv("AA_TEST_ADMISSION_ROOT")) {
        const std::filesystem::path root{child_root};
        runtime_real_admission = true;
        runtime_fail_before_admission = std::string{std::getenv("AA_TEST_ADMISSION_FAILURE")} == "1";
        admission_state = std::make_shared<aa::test::usb_aoa::LinkState>();
        runtime_connects.store(0);
        runtime_ciphers.store(0);
        shutdown_observation = nullptr;
        g_running.store(true);
        const aa::trust::WiredIdentity second{
            "04e8", "6860", "SECOND-PRIVATE-USB", "SAMSUNG", "SAMSUNG_Android",
            "SECOND-PRIVATE-AOA", "1-2.2"};
        const auto label = aa::trust::redacted_label(aa::trust::TransportIdentity{second});
        const auto redacted_port = aa::diagnostics::redact_identifier(second.port_context);
        std::vector<std::string> args{"receiver", "--port", "1-2.2", "--no-bus", "--store",
            (root / "approved.json").string(), "--video-socket", (root / "video").string(),
            "--input-socket", (root / "input").string(), "--duration-ms", "100"};
        std::vector<char *> argv;
        argv.reserve(args.size());
        for (auto &arg : args) {
            argv.push_back(arg.data());
        }
        const int code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
        {
            std::ofstream metrics(root / "metrics");
            metrics << runtime_connects.load() << ' ' << runtime_ciphers.load() << ' '
                    << admission_state->switches() << ' ' << admission_state->claims() << ' '
                    << label << ' ' << redacted_port;
        }
        std::fflush(stdout);
        ::_exit(code);
    }
    AdmissionResult result;
    char directory[] = "/tmp/wired-admission-XXXXXX";
    const char *created = ::mkdtemp(directory);
    EXPECT_NE(created, nullptr);
    if (!created) {
        result.status = -1;
        return result;
    }
    const std::filesystem::path root{created};
    const auto store_path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{store_path};
    EXPECT_TRUE(initial.load().has_value());
    const aa::trust::WiredIdentity first{
        "04e8", "6860", "FIRST-PRIVATE-USB", "SAMSUNG", "SAMSUNG_Android",
        "FIRST-PRIVATE-AOA", "1-2.1"};
    EXPECT_TRUE(initial.approve(aa::trust::TransportIdentity{first}).has_value());
    std::string root_env = "AA_TEST_ADMISSION_ROOT=" + root.string();
    std::string failure_env = pre_admission_failure ? "AA_TEST_ADMISSION_FAILURE=1"
                                                   : "AA_TEST_ADMISSION_FAILURE=0";
    std::vector<char *> environment;
    for (char **entry = ::environ; *entry != nullptr; ++entry) {
        environment.push_back(*entry);
    }
    environment.push_back(root_env.data());
    environment.push_back(failure_env.data());
    environment.push_back(nullptr);
    std::string executable = "/proc/self/exe";
    std::string filter = pre_admission_failure
        ? "--gtest_filter=WiredReceiver.PreAdmissionFailureEmitsNoAttemptAttribution"
        : "--gtest_filter=WiredReceiver.RejectedAttemptEmitsCapturedPseudonymAndPort";
    std::string repeat = "--gtest_repeat=1";
    char *child_argv[]{executable.data(), filter.data(), repeat.data(), nullptr};
    const int capture_fd = ::open((root / "stdout").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    EXPECT_GE(capture_fd, 0);
    std::fflush(nullptr);
    const pid_t child = ::fork();
    EXPECT_GE(child, 0);
    if (child == 0) {
        if (capture_fd < 0 || ::dup2(capture_fd, STDOUT_FILENO) < 0) {
            ::_exit(90);
        }
        ::close(capture_fd);
        ::execve(executable.c_str(), child_argv, environment.data());
        ::_exit(91);
    }
    if (capture_fd >= 0) {
        ::close(capture_fd);
    }
    if (child > 0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        for (;;) {
            const auto waited = ::waitpid(child, &result.status, WNOHANG);
            if (waited == child) {
                break;
            }
            if (waited < 0 || std::chrono::steady_clock::now() >= deadline) {
                result.watchdog_fired = true;
                (void)::kill(child, SIGKILL);
                (void)::waitpid(child, &result.status, 0);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        std::ifstream capture(root / "stdout");
        result.output.assign(std::istreambuf_iterator<char>{capture}, {});
        std::ifstream metrics(root / "metrics");
        metrics >> result.connects >> result.ciphers >> result.switches >> result.claims
                >> result.expected_label >> result.expected_port;
    }
    std::filesystem::remove_all(root);
    return result;
}

void expect_admission_exit(const AdmissionResult &result, int claims) {
    ASSERT_FALSE(result.watchdog_fired) << "ADMISSION_WATCHDOG_FIRED";
    ASSERT_TRUE(WIFEXITED(result.status)) << result.status;
    EXPECT_EQ(WEXITSTATUS(result.status), 3) << result.output;
    EXPECT_EQ(result.connects, 1);
    EXPECT_EQ(result.switches, 1);
    EXPECT_EQ(result.claims, claims);
    EXPECT_EQ(result.ciphers, 0) << "rejected attempt reached TLS construction";
    EXPECT_EQ(result.output.find("\"event\":\"ready\""), std::string::npos);
    EXPECT_EQ(result.output.find("\"event\":\"active\""), std::string::npos);
    EXPECT_EQ(result.output.find("\"to_state\":\"active\""), std::string::npos);
}

std::vector<std::string> link_errors(const std::string &output) {
    std::vector<std::string> errors;
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("\"detail\":\"link\"") != std::string::npos) {
            errors.push_back(std::move(line));
        }
    }
    return errors;
}

TEST(WiredReceiver, RejectedAttemptEmitsCapturedPseudonymAndPort) {
    const aa::trust::WiredIdentity second{
        "04e8", "6860", "SECOND-PRIVATE-USB", "SAMSUNG", "SAMSUNG_Android",
        "SECOND-PRIVATE-AOA", "1-2.2"};
    const auto result = run_admission_child(false);
    const auto &label = result.expected_label;
    const auto &port = result.expected_port;
    ASSERT_FALSE(label.empty());
    ASSERT_FALSE(port.empty());
    expect_admission_exit(result, 1);
    const auto errors = link_errors(result.output);
    ASSERT_EQ(errors.size(), 1U) << result.output;
    EXPECT_NE(errors[0].find("\"phone_id\":\"" + label + "\""), std::string::npos)
        << "CAPTURED_PSEUDONYM_MISSING: " << errors[0];
    EXPECT_NE(errors[0].find("\"port\":\"" + port + "\""), std::string::npos)
        << "SECOND_PORT_MISSING: " << errors[0];
    EXPECT_EQ(errors[0], "{\"event\":\"err\",\"detail\":\"link\",\"code\":\"transport_unauthorized_peer\","
                         "\"phone_id\":\"" + label + "\",\"port\":\"" + port + "\"}");
    const auto key = aa::trust::validated_key(aa::trust::TransportIdentity{second});
    ASSERT_TRUE(key.has_value());
    for (const auto &raw : {second.usb_serial, second.aoa_serial, second.aoa_manufacturer,
                            second.aoa_model, second.port_context, key.value(),
                            std::string{"FIRST-PRIVATE"}}) {
        EXPECT_EQ(result.output.find(raw), std::string::npos) << "raw identity leaked: " << raw;
    }
}

// #133 end to end over the real session bus: the receiver refuses an unknown
// phone, holds enrolment open, and only the registered consumer's explicit
// yes on the presented candidate writes that exact phone to the store.
struct EnrolmentResult {
    int status{};
    bool watchdog_fired = false;
    std::string output;
    aa::tools::enrol::Outcome outcome{aa::tools::enrol::Outcome::failed};
    std::string consumer_output;
    bool approved = false;
    bool other_approved = false;
    // Executable consumer only (aa-wired-enrol over a stdin pipe).
    int consumer_status{-1};
    std::chrono::milliseconds consumer_elapsed{};
    bool consumer_cancelled = false;
};

const aa::trust::WiredIdentity kEnrolPhone{
    "04e8", "6860", "SECOND-PRIVATE-USB", "SAMSUNG", "SAMSUNG_Android",
    "SECOND-PRIVATE-AOA", "1-2.2"};

struct EnrolmentCase {
    const char* filter{};
    const char* answer{"n"};        // in-process EnrolFlow answer
    const char* duration_ms{"3000"};
    bool dir_fsync_fault = false;   // receiver: every directory fsync fails (#141 B2)
    const char* failing_stall_ms{};  // receiver: the disk hangs until then, and the write fails (#90)
    bool executable_partial = false;  // real aa-wired-enrol fed "y" with no newline (#141 B3)
};

// Runs the real aa-wired-enrol with stdin on a pipe that receives a partial
// line and stays open. A short --answer-budget-ms must decline and cancel.
void run_partial_line_consumer(const std::filesystem::path& root, EnrolmentResult& result) {
    auto observer = aa::ipc::ControlBusClient::connect();
    EXPECT_TRUE(observer.has_value());
    int input[2]{-1, -1};
    EXPECT_EQ(::pipe2(input, O_CLOEXEC), 0);
    const int output_fd = ::open((root / "consumer").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    EXPECT_GE(output_fd, 0);
    std::string executable = AA_WIRED_ENROL_EXE;
    std::string name_flag = "--consumer-name", name = "org.custom.WiredEnrolTest1";
    std::string budget_flag = "--answer-budget-ms", budget = "300";
    char* argv[]{executable.data(), name_flag.data(), name.data(), budget_flag.data(), budget.data(), nullptr};
    const auto started = std::chrono::steady_clock::now();
    std::fflush(nullptr);
    const pid_t consumer = ::fork();
    EXPECT_GE(consumer, 0);
    if (consumer == 0) {
        if (::dup2(input[0], STDIN_FILENO) < 0 || ::dup2(output_fd, STDOUT_FILENO) < 0) ::_exit(90);
        ::execve(executable.c_str(), argv, ::environ);
        ::_exit(91);
    }
    ::close(input[0]);
    if (output_fd >= 0) ::close(output_fd);
    EXPECT_EQ(::write(input[1], "y", 1), 1);  // partial line; the writer stays open
    const auto watchdog = started + std::chrono::seconds{10};
    for (;;) {
        const auto waited = ::waitpid(consumer, &result.consumer_status, WNOHANG);
        if (waited == consumer) break;
        if (waited < 0 || std::chrono::steady_clock::now() >= watchdog) {
            result.watchdog_fired = true;
            (void)::kill(consumer, SIGKILL);
            (void)::waitpid(consumer, &result.consumer_status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    result.consumer_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    ::close(input[1]);
    std::ifstream capture(root / "consumer");
    result.consumer_output = std::string{std::istreambuf_iterator<char>{capture}, {}};
    if (!observer.has_value()) return;
    // CancelPhonePairing is the only path that emits the pairing_closed diagnostic.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!result.consumer_cancelled && std::chrono::steady_clock::now() < until) {
        const auto signal = observer.value().wait_signal(aa::core::Milliseconds{200});
        if (signal && signal.value().member == "DiagnosticEvent" && signal.value().event == "pairing_closed")
            result.consumer_cancelled = true;
    }
}

EnrolmentResult run_enrolment_child(const EnrolmentCase& run) {
    if (const char* child_root = std::getenv("AA_TEST_ENROL_ROOT")) {
        const std::filesystem::path root{child_root};
        runtime_real_admission = true;
        runtime_fail_before_admission = false;
        admission_state = std::make_shared<aa::test::usb_aoa::LinkState>();
        runtime_connects.store(0);
        shutdown_observation = nullptr;
        g_running.store(true);
        // The phone the receiver left in accessory mode, for #539.
        runtime_fake_usb_from_attempt = 1;
        ::setenv("AA_FAKE_LIBUSB_SCENARIO", "accessory-ready", 1);
        ::setenv("AA_FAKE_LIBUSB_PORT", "2", 1);
        ::setenv("AA_FAKE_LIBUSB_LOG", (root / "usb.calls").c_str(), 1);
        if (std::getenv("AA_TEST_ENROL_DIR_FSYNC_FAULT") != nullptr) {
            aa::trust::test::faults::arm(aa::trust::test::faults::Fault::dir_fsync);
        }
        if (const char* stall = std::getenv("AA_TEST_ENROL_FAILING_STALL")) {
            // Never destroyed: this process leaves through _exit().
            auto* disk = new aa::trust::test::faults::ScopedStall;
            aa::trust::test::faults::arm(aa::trust::test::faults::Fault::temp_fsync);
            disk->release_after(std::chrono::milliseconds{std::atoi(stall)});
        }
        std::vector<std::string> args{"receiver", "--port", "1-2.2", "--wired-enrolment", "--store",
            (root / "approved.json").string(), "--video-socket", (root / "video").string(),
            "--input-socket", (root / "input").string(), "--duration-ms",
            std::getenv("AA_TEST_ENROL_DURATION")};
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        const int code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
        std::fflush(stdout);
        ::_exit(code);
    }
    EnrolmentResult result;
    char directory[] = "/tmp/wired-enrol-XXXXXX";
    const char* created = ::mkdtemp(directory);
    EXPECT_NE(created, nullptr);
    if (!created) return result;
    const std::filesystem::path root{created};
    {
        aa::trust::ApprovedPhoneStore initial{root / "approved.json"};
        EXPECT_TRUE(initial.load().has_value());
        EXPECT_TRUE(initial.approve(aa::trust::TransportIdentity{aa::trust::WiredIdentity{
            "04e8", "6860", "FIRST-PRIVATE-USB", "SAMSUNG", "SAMSUNG_Android",
            "FIRST-PRIVATE-AOA", "1-2.1"}}).has_value());
    }
    std::string root_env = "AA_TEST_ENROL_ROOT=" + root.string();
    std::string duration_env = std::string{"AA_TEST_ENROL_DURATION="} + run.duration_ms;
    std::string fault_env = "AA_TEST_ENROL_DIR_FSYNC_FAULT=1";
    std::vector<char*> environment;
    for (char** entry = ::environ; *entry != nullptr; ++entry) environment.push_back(*entry);
    environment.push_back(root_env.data());
    environment.push_back(duration_env.data());
    if (run.dir_fsync_fault) environment.push_back(fault_env.data());
    std::string stall_env = std::string{"AA_TEST_ENROL_FAILING_STALL="} +
                            (run.failing_stall_ms ? run.failing_stall_ms : "");
    if (run.failing_stall_ms) environment.push_back(stall_env.data());
    environment.push_back(nullptr);
    std::string executable = "/proc/self/exe";
    std::string gtest_filter = std::string{"--gtest_filter="} + run.filter;
    char* child_argv[]{executable.data(), gtest_filter.data(), nullptr};
    const int capture_fd = ::open((root / "stdout").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    EXPECT_GE(capture_fd, 0);
    std::fflush(nullptr);
    const pid_t child = ::fork();
    EXPECT_GE(child, 0);
    if (child == 0) {
        if (capture_fd < 0 || ::dup2(capture_fd, STDOUT_FILENO) < 0) ::_exit(90);
        ::close(capture_fd);
        ::execve(executable.c_str(), child_argv, environment.data());
        ::_exit(91);
    }
    if (capture_fd >= 0) ::close(capture_fd);
    const auto read_output = [&] {
        std::ifstream capture(root / "stdout");
        return std::string{std::istreambuf_iterator<char>{capture}, {}};
    };
    const auto watchdog = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (read_output().find("\"event\":\"wired_enrolment_open\"") == std::string::npos &&
           std::chrono::steady_clock::now() < watchdog && ::waitpid(child, nullptr, WNOHANG) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    if (run.executable_partial) {
        run_partial_line_consumer(root, result);
    } else {
        auto client = aa::ipc::ControlBusClient::connect();
        EXPECT_TRUE(client.has_value());
        if (client.has_value()) {
            std::ostringstream consumer;
            const std::string answer = run.answer;
            result.outcome = aa::tools::enrol::run(
                client.value(), aa::ipc::BusName{"org.custom.WiredEnrolTest1"}, consumer,
                [answer](aa::core::Milliseconds) { return std::optional<std::string>{answer}; });
            result.consumer_output = consumer.str();
        }
    }
    for (;;) {
        const auto waited = ::waitpid(child, &result.status, WNOHANG);
        if (waited == child) break;
        if (waited < 0 || std::chrono::steady_clock::now() >= watchdog) {
            result.watchdog_fired = true;
            (void)::kill(child, SIGKILL);
            (void)::waitpid(child, &result.status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    result.output = read_output();
    {
        // However it was answered, the phone's car session ends (#539).
        std::ifstream log{root / "usb.calls"};
        const std::string calls{std::istreambuf_iterator<char>{log}, {}};
        EXPECT_EQ(count_substr(calls, "libusb_reset_device"), 1U) << calls;
        EXPECT_NE(result.output.find("\"event\":\"enrol_phone_released\""), std::string::npos) << result.output;
    }
    aa::trust::ApprovedPhoneStore after{root / "approved.json"};
    EXPECT_TRUE(after.load().has_value());
    result.approved = aa::transport::admit_via(after)(kEnrolPhone);
    auto elsewhere = kEnrolPhone;
    elsewhere.usb_serial = "THIRD-PRIVATE-USB";
    elsewhere.aoa_serial = "THIRD-PRIVATE-AOA";
    result.other_approved = aa::transport::admit_via(after)(elsewhere);
    std::filesystem::remove_all(root);
    return result;
}

TEST(WiredReceiverEnrolment, ExplicitYesApprovesTheRefusedPhone) {
    const auto result = run_enrolment_child(
        {.filter = "WiredReceiverEnrolment.ExplicitYesApprovesTheRefusedPhone", .answer = "y",
         .duration_ms = "20000"});
    ASSERT_FALSE(result.watchdog_fired) << result.output;
    ASSERT_TRUE(WIFEXITED(result.status)) << result.status;
    EXPECT_EQ(WEXITSTATUS(result.status), 0) << result.output;
    EXPECT_EQ(result.outcome, aa::tools::enrol::Outcome::approved) << result.consumer_output;
    EXPECT_TRUE(result.approved);
    EXPECT_FALSE(result.other_approved);
    const auto label = aa::trust::redacted_label(aa::trust::TransportIdentity{kEnrolPhone});
    EXPECT_NE(result.output.find("\"event\":\"wired_enrolment_approved\""), std::string::npos)
        << result.output;
    EXPECT_EQ(result.output.find("\"event\":\"ready\""), std::string::npos)
        << "an enrolment approval must not start a session on the refused link";
    for (const std::string raw : {"SECOND-PRIVATE-USB", "SECOND-PRIVATE-AOA"}) {
        EXPECT_EQ(result.output.find(raw), std::string::npos) << raw;
        EXPECT_EQ(result.consumer_output.find(raw), std::string::npos) << raw;
    }
}

TEST(WiredReceiverEnrolment, ExplicitNoWritesNothing) {
    const auto result = run_enrolment_child(
        {.filter = "WiredReceiverEnrolment.ExplicitNoWritesNothing", .answer = "n"});
    ASSERT_FALSE(result.watchdog_fired) << result.output;
    ASSERT_TRUE(WIFEXITED(result.status)) << result.status;
    EXPECT_EQ(WEXITSTATUS(result.status), 3) << result.output;
    EXPECT_EQ(result.outcome, aa::tools::enrol::Outcome::declined) << result.consumer_output;
    EXPECT_FALSE(result.approved);
    EXPECT_NE(result.output.find("\"event\":\"wired_enrolment_closed\""), std::string::npos)
        << result.output;
}

// #141 B2 through the receiver loop: the directory sync after the store rename
// fails (and keeps failing through the bounded retry). The yes is not a
// durable success anywhere: the consumer gets NotDurable, the receiver logs
// wired_enrolment_not_durable (never wired_enrolment_approved) and exits 1,
// even though the renamed file now admits the phone.
TEST(WiredReceiverEnrolment, DirectorySyncFailureIsNotADurableApproval) {
    const auto result = run_enrolment_child(
        {.filter = "WiredReceiverEnrolment.DirectorySyncFailureIsNotADurableApproval", .answer = "y",
         .duration_ms = "20000", .dir_fsync_fault = true});
    ASSERT_FALSE(result.watchdog_fired) << result.output;
    ASSERT_TRUE(WIFEXITED(result.status)) << result.status;
    EXPECT_EQ(WEXITSTATUS(result.status), 1) << result.output;
    EXPECT_EQ(result.outcome, aa::tools::enrol::Outcome::failed) << result.consumer_output;
    EXPECT_NE(result.consumer_output.find("trust_store_not_durable"), std::string::npos)
        << result.consumer_output;
    EXPECT_EQ(result.consumer_output.find("approved:"), std::string::npos) << result.consumer_output;
    EXPECT_NE(result.output.find("\"event\":\"wired_enrolment_not_durable\""), std::string::npos)
        << result.output;
    EXPECT_EQ(result.output.find("\"event\":\"wired_enrolment_approved\""), std::string::npos)
        << result.output;
    EXPECT_EQ(result.output.find("\"event\":\"ready\""), std::string::npos) << result.output;
    EXPECT_TRUE(result.approved) << "the committed record is kept, not rolled back";
}

// #90 through the receiver loop: the write hangs past the end of the window and
// then fails. The receiver stays until the client has read "failed", instead of
// leaving it with an unknown result.
TEST(WiredReceiverEnrolment, FailedSlowSaveIsReportedAfterTheWindowHasClosed) {
    const auto result = run_enrolment_child(
        {.filter = "WiredReceiverEnrolment.FailedSlowSaveIsReportedAfterTheWindowHasClosed", .answer = "y",
         .duration_ms = "3000", .failing_stall_ms = "5000"});
    ASSERT_FALSE(result.watchdog_fired) << result.output;
    ASSERT_TRUE(WIFEXITED(result.status)) << result.status;
    EXPECT_EQ(WEXITSTATUS(result.status), 3) << result.output;
    EXPECT_NE(result.consumer_output.find("saving the approval"), std::string::npos) << result.consumer_output;
    EXPECT_EQ(result.outcome, aa::tools::enrol::Outcome::failed) << result.consumer_output;
    EXPECT_FALSE(result.approved);
}

// #141 B3 at executable level: the real aa-wired-enrol, stdin a pipe holding
// "y" with no newline and never closed, a 300 ms answer budget. It must
// decline (exit 1) promptly and cancel the request; nothing is approved.
TEST(WiredReceiverEnrolment, PartialAnswerLineOnAnOpenPipeDeclinesInTime) {
    const auto result = run_enrolment_child(
        {.filter = "WiredReceiverEnrolment.PartialAnswerLineOnAnOpenPipeDeclinesInTime",
         .duration_ms = "4000", .executable_partial = true});
    ASSERT_FALSE(result.watchdog_fired) << result.output << result.consumer_output;
    ASSERT_TRUE(WIFEXITED(result.consumer_status)) << result.consumer_status;
    EXPECT_EQ(WEXITSTATUS(result.consumer_status), 1) << result.consumer_output;
    EXPECT_LT(result.consumer_elapsed, std::chrono::seconds{5}) << result.consumer_output;
    EXPECT_NE(result.consumer_output.find("not approved"), std::string::npos) << result.consumer_output;
    EXPECT_TRUE(result.consumer_cancelled) << "CancelPhonePairing was not observed";
    ASSERT_TRUE(WIFEXITED(result.status)) << result.status;
    EXPECT_EQ(WEXITSTATUS(result.status), 3) << result.output;
    EXPECT_FALSE(result.approved);
}

TEST(WiredReceiver, PreAdmissionFailureEmitsNoAttemptAttribution) {
    const auto result = run_admission_child(true);
    expect_admission_exit(result, 0);
    const auto errors = link_errors(result.output);
    ASSERT_EQ(errors.size(), 1U) << result.output;
    EXPECT_EQ(errors[0], "{\"event\":\"err\",\"detail\":\"link\",\"code\":\"transport_unavailable\"}");
    EXPECT_EQ(errors[0].find("phone_id"), std::string::npos);
    EXPECT_EQ(errors[0].find("\"port\""), std::string::npos);
}

class RejectAudio final : public aa::audio::detail::ObservedAudioSink {
  public:
    aa::core::Result<void> write(const aa::audio::MixedChunk &) override {
        return aa::Error{aa::ErrorCode::transport_io};
    }
    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    aa::audio::RenderBarrierStats render_stats() const override { return {}; }
};

// A failed sink write is survived by reopening the sink (#60). These cases
// cover a sink that stays broken: its replacement cannot open.
ConcreteAudioRenderWorker::OpenRouter first_open_only(ConcreteAudioRenderWorker::OpenRouter open) {
    return [open = std::move(open), opens = std::make_shared<int>(0)](
               const aa::audio::RouterConfig &config) -> aa::core::Result<aa::audio::AudioRouter> {
        if ((*opens)++ != 0) { return aa::Error{aa::ErrorCode::audio_sink_unavailable}; }
        return open(config);
    };
}

TEST(WiredReceiver, FailedAudioPumpAcksAdmissionAndEmitsNoRenderedDelivery) {
    ReceiverLogScope logging{g_running};
    ConcreteAudioRenderWorker sink{pcm_router_config(), first_open_only([](const auto &config) {
        return aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<RejectAudio>());
    })};
    ASSERT_TRUE(sink.ready());
    const auto pcm = wiredtest::pcm_unit();
    aa::protocol::MessageView message{
        {aa::protocol::ChannelRole::media_audio, 1, {}}, pcm};
    capture_receiver_stdout();
    const auto result = sink.submit(message, {message.header.channel, 0, 1, 1});
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(sink.outstanding());
    // Admission credit (ACK-after-admission contract): the credit is earned
    // when the job is copied and reserved and survives the render failure
    // below; the failure still latches typed and no post-render delivery
    // evidence (audio_chunks) is ever emitted.
    const auto completion = sink.take_completion(std::chrono::steady_clock::now() +
                                                 std::chrono::seconds{2});
    ASSERT_TRUE(completion);
    EXPECT_EQ(*completion, (aa::channels::AvDeliveryId{message.header.channel, 0, 1, 1}));
    ASSERT_TRUE(sink.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_FALSE(sink.finish());
    const auto output = captured_receiver_stdout();
    ASSERT_TRUE(sink.failure());
    EXPECT_EQ(sink.failure()->code(), aa::ErrorCode::audio_sink_unavailable);
    EXPECT_EQ(output.find("audio_chunks"), std::string::npos)
        << "failed pump emitted rendered-delivery evidence: " << output;
}

struct RuntimeResult {
    int code;
    std::string output;
    std::chrono::steady_clock::duration elapsed;
    std::string record; // last-run-wired
};

RuntimeResult run_runtime(bool recovers, int duration_ms = 0, bool quiet = false) {
    char directory[] = "/tmp/wired-runtime-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore store{path};
    EXPECT_TRUE(store.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    EXPECT_TRUE(store.approve(aa::trust::TransportIdentity{identity}).has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_recovers = recovers;
    runtime_quiet = quiet;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    g_running.store(true);
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--no-bus", "--store",
                                  path.string(), "--video-socket", (root / "video").string(),
                                  "--input-socket", (root / "input").string(), "--duration-ms",
                                   duration_ms > 0 ? std::to_string(duration_ms)
                                                   : recovers ? "1000" : "6500"};
    args.insert(args.end(), runtime_extra_args.begin(), runtime_extra_args.end());
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    capture_receiver_stdout();
    const auto began = std::chrono::steady_clock::now();
    const int code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    const auto elapsed = std::chrono::steady_clock::now() - began;
    auto output = captured_receiver_stdout();
    std::ifstream written{root / "last-run-wired"};
    std::string record{std::istreambuf_iterator<char>{written}, {}};
    std::filesystem::remove_all(root);
    return {code, std::move(output), elapsed, std::move(record)};
}

TEST(WiredReceiver, EveryEndAfterTheSoundOutputWasTriedClosesTheRunRecord) {
    const auto clean = run_runtime(false, 20, true);
    EXPECT_EQ(clean.code, 0) << clean.output;
    EXPECT_TRUE(clean.record.starts_with("version 1\nstate closed\n")) << clean.record;
    EXPECT_NE(clean.record.find("\nsound_tail played\n"), std::string::npos) << clean.record;
    EXPECT_NE(clean.record.find("\ninput_dropped 0\n"), std::string::npos) << clean.record;
    // The record is open here, before the output is.
    runtime_sink_request_override = [](const auto &) -> aa::audio::detail::SinkOpenOutcome {
        return {nullptr, {}};
    };
    const auto failed = run_runtime(false, 20, true);
    runtime_sink_request_override = {};
    EXPECT_EQ(failed.code, 3) << failed.output;
    EXPECT_TRUE(failed.record.starts_with("version 1\nstate closed\n")) << failed.record;
    g_running.store(true);
}

TEST(WiredReceiver, StdoutLogFailureConvertsCleanMainExitAndPreservesEarlyFailure) {
    // Given: real stdout ENOSPC, injected only after the runtime capture starts.
    const int full = ::open("/dev/full", O_WRONLY | O_CLOEXEC);
    ASSERT_GE(full, 0);
    runtime_sink_request_override = [&](const auto &) -> aa::audio::detail::SinkOpenOutcome {
        EXPECT_EQ(::dup2(full, aa::tools::json_fd()), aa::tools::json_fd());
        return {std::make_unique<wiredtest::RecordingObservedSink>(
            std::make_shared<wiredtest::AudioObs>()), {}};
    };
    // When: an otherwise clean actual-main invocation finishes with undelivered logs.
    const auto result = run_runtime(false, 20, true);
    runtime_sink_request_override = {};
    // Then: the owning wrapper converts 0 to 1 and an early nonzero stays nonzero.
    EXPECT_EQ(result.code, 1);
    EXPECT_FALSE(g_running.load());
    {
        StdoutRestore restore;
        EXPECT_GE(restore.saved, 0);
        EXPECT_EQ(::dup2(full, STDOUT_FILENO), STDOUT_FILENO);
        std::string executable = "receiver", port_flag = "--port", port = "1-2.1";
        std::string store_flag = "--store", path = "/dev/null/invalid-approved.json";
        char *args[]{executable.data(), port_flag.data(), port.data(), store_flag.data(), path.data()};
        g_running.store(true);
        const int code = wired_receiver_main(5, args);
        restore.restore();
        EXPECT_EQ(code, 3);
        EXPECT_FALSE(g_running.load());
    }
    ::close(full);
    EXPECT_EQ(aa::wired_receiver::active_stdout_log.load(), nullptr);
    g_running.store(true);
}

// A pipe whose write end is already full and nobody reads: a blocking write
// to it stalls until the read end closes.
bool make_stalled_pipe(int (&fds)[2]) {
    if (::pipe2(fds, O_CLOEXEC) != 0) { return false; }
    const int flags = ::fcntl(fds[1], F_GETFL);
    if (::fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) != 0) { return false; }
    const std::string junk(4096, 'j');
    while (::write(fds[1], junk.data(), junk.size()) > 0) {}
    return ::fcntl(fds[1], F_SETFL, flags) == 0;
}

// Library-like stdio burst well beyond the stray-stdout buffer; returns how long
// the printing thread was held.
std::chrono::steady_clock::duration library_stdio_burst(std::size_t bytes) {
    const std::string line(1023, 'n');
    const auto began = std::chrono::steady_clock::now();
    for (std::size_t sent = 0; sent < bytes; sent += line.size() + 1) { std::puts(line.c_str()); }
    std::fflush(stdout);
    return std::chrono::steady_clock::now() - began;
}

// Closes a stalled pipe's read end with SIGPIPE ignored, so a writer still
// blocked on it fails with EPIPE instead of killing the test binary.
void release_stalled_pipe(int &read_end) {
    struct sigaction ignore{}, previous{};
    ignore.sa_handler = SIG_IGN;
    ::sigaction(SIGPIPE, &ignore, &previous);
    ::close(read_end);
    read_end = -1;
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    ::sigaction(SIGPIPE, &previous, nullptr);
}

bool all_json_lines(const std::string &output) {
    std::istringstream lines{output};
    for (std::string line; std::getline(lines, line);) {
        if (line.size() < 2 || line.front() != '{' || line.back() != '}') { return false; }
    }
    return true;
}

TEST(WiredReceiver, LibraryStdioNeverBlocksTheReceiverOnAStalledStderr) {
    // Given: stderr is a full pipe nobody reads (a stalled journal or log
    // collector) while the JSON stdout is healthy, and a library inside the run
    // prints far more than the stray-stdout buffer holds.
    int stalled[2]{-1, -1};
    ASSERT_TRUE(make_stalled_pipe(stalled));
    const int saved_stderr = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    ASSERT_GE(saved_stderr, 0);
    ASSERT_EQ(::dup2(stalled[1], STDERR_FILENO), STDERR_FILENO);
    std::atomic<std::int64_t> held_ms{-1};
    runtime_sink_request_override = [&](const auto &) -> aa::audio::detail::SinkOpenOutcome {
        held_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
            library_stdio_burst(256 * 1024)).count());
        return {std::make_unique<wiredtest::RecordingObservedSink>(
            std::make_shared<wiredtest::AudioObs>()), {}};
    };
    // When: the receiver runs and exits.
    auto run = std::async(std::launch::async, [] { return run_runtime(false, 20, true); });
    const bool returned = run.wait_for(std::chrono::seconds{20}) == std::future_status::ready;
    if (!returned) { release_stalled_pipe(stalled[0]); }
    const auto result = run.get();
    runtime_sink_request_override = {};
    ASSERT_EQ(::dup2(saved_stderr, STDERR_FILENO), STDERR_FILENO);
    ::close(saved_stderr);
    if (stalled[0] >= 0) { release_stalled_pipe(stalled[0]); }
    ::close(stalled[1]);
    // Then: neither the printing thread nor the run waited on stderr, and
    // stdout is pure JSON.
    ASSERT_TRUE(returned) << "RECEIVER_BLOCKED_ON_STALLED_STDERR";
    EXPECT_GE(held_ms.load(), 0);
    EXPECT_LT(held_ms.load(), 1000);
    EXPECT_LT(result.elapsed, std::chrono::seconds{5});
    EXPECT_TRUE(all_json_lines(result.output)) << result.output;
    g_running.store(true);
}

TEST(WiredReceiver, LibraryStdoutTextNeverReachesTheJsonStdout) {
    // Given: a library inside the run writes free text to stdout, through C
    // stdio (as the Jetson NVIDIA V4L2 codec does with puts("Opening in
    // BLOCKING MODE")) and through a raw write(1).
    FILE *const before = stdout;
    runtime_sink_request_override = [&](const auto &) -> aa::audio::detail::SinkOpenOutcome {
        std::puts("LIBRARY_STDIO_MARKER");
        std::printf("LIBRARY_PRINTF_MARKER %d\n", 1);
        static constexpr char raw[] = "LIBRARY_RAW_MARKER\n";
        EXPECT_EQ(::write(STDOUT_FILENO, raw, sizeof raw - 1), static_cast<ssize_t>(sizeof raw - 1));
        return {std::make_unique<wiredtest::RecordingObservedSink>(
            std::make_shared<wiredtest::AudioObs>()), {}};
    };
    // When: the receiver runs and exits.
    const auto result = run_runtime(false, 20, true);
    runtime_sink_request_override = {};
    // Then: none of it reached the JSON stdout, which is still a JSON stream,
    // and the C stdout stream was never swapped.
    EXPECT_EQ(result.output.find("MARKER"), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"event\":\"stopping\""), std::string::npos) << result.output;
    EXPECT_TRUE(all_json_lines(result.output)) << result.output;
    EXPECT_EQ(stdout, before);
    g_running.store(true);
}

TEST(WiredReceiver, ReceiverShutdownIsBoundedWithAFullQueueAndAStalledStdout) {
    // Given: stdout becomes a pipe nobody reads and that is already full, so the
    // native write stalls; the receiver is then run until the test stops it.
    int stalled[2]{-1, -1};
    ASSERT_EQ(::pipe(stalled), 0);
    const int flags = ::fcntl(stalled[1], F_GETFL);
    ASSERT_EQ(::fcntl(stalled[1], F_SETFL, flags | O_NONBLOCK), 0);
    const std::string junk(4096, 'j');
    while (::write(stalled[1], junk.data(), junk.size()) > 0) {}
    ASSERT_EQ(::fcntl(stalled[1], F_SETFL, flags), 0);
    std::atomic<bool> stdout_stalled{false};
    std::atomic<bool> queue_full{false};
    std::atomic<std::int64_t> held_ms{-1};
    const int saved_stderr = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    ASSERT_GE(saved_stderr, 0);
    runtime_sink_request_override = [&](const auto &) -> aa::audio::detail::SinkOpenOutcome {
        // And library stdio text, as the Jetson NVIDIA V4L2 codec puts() when
        // nvv4l2decoder opens: it must not wait in a stdio buffer for a flush
        // into the stalled pipe.
        std::puts("Opening in BLOCKING MODE");
        EXPECT_EQ(::dup2(stalled[1], aa::tools::json_fd()), aa::tools::json_fd());
        // And stderr shares the stalled sink (one pipe for both, as a log
        // collector does): more library text must still never block.
        EXPECT_EQ(::dup2(stalled[1], STDERR_FILENO), STDERR_FILENO);
        held_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
            library_stdio_burst(256 * 1024)).count());
        stdout_stalled.store(true);
        return {std::make_unique<wiredtest::RecordingObservedSink>(
            std::make_shared<wiredtest::AudioObs>()), {}};
    };
    // And a stop signal that arrives once the log queue is full.
    std::thread stopper([&] {
        const auto give_up = LogClock::now() + std::chrono::seconds{20};
        while (LogClock::now() < give_up && !stdout_stalled.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        aa::wired_receiver::StdoutLog *log = nullptr;
        while (LogClock::now() < give_up && (log = aa::wired_receiver::active_stdout_log.load()) == nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        // Distinct kinds: each has its own token bucket, and media never blocks.
        for (int round = 0; log && round < 200 && log->outstanding().second < aa::wired_receiver::StdoutLog::entry_capacity;
             ++round) {
            for (int kind = 0; kind < 32; ++kind) {
                const auto name = "fill" + std::to_string(kind);
                for (int i = 0; i < 100; ++i) { (void)log->submit_media(name, "{}"); }
            }
        }
        queue_full.store(log && log->outstanding().second == aa::wired_receiver::StdoutLog::entry_capacity);
        g_running.store(false);
    });
    // When: the receiver shuts down (video_outlet.close(), `stopping`, finish()).
    auto run = std::async(std::launch::async, [] { return run_runtime(false, 0, true); });
    const bool returned = run.wait_for(std::chrono::seconds{30}) == std::future_status::ready;
    if (!returned) {
        release_stalled_pipe(stalled[0]); // EPIPE latches the sink error and unwinds every waiter.
    }
    const auto result = run.get();
    stopper.join();
    runtime_sink_request_override = {};
    EXPECT_EQ(::dup2(saved_stderr, STDERR_FILENO), STDERR_FILENO);
    ::close(saved_stderr);
    ::close(stalled[1]);
    // Writers the receiver left blocked on the pipe (StdoutLog, stray stdout)
    // wake with EPIPE here and finish before the test moves on or exits.
    if (stalled[0] >= 0) { release_stalled_pipe(stalled[0]); }
    // Then: shutdown is bounded (about 2 s per bounded stage) and reports the lost logs.
    ASSERT_TRUE(returned) << "RECEIVER_SHUTDOWN_BLOCKED_ON_STALLED_STDOUT";
    EXPECT_TRUE(stdout_stalled.load());
    EXPECT_GE(held_ms.load(), 0);
    EXPECT_LT(held_ms.load(), 1000);
    EXPECT_TRUE(queue_full.load());
    EXPECT_LT(result.elapsed, std::chrono::seconds{12});
    EXPECT_NE(result.code, 0);
    EXPECT_EQ(aa::wired_receiver::active_stdout_log.load(), nullptr);
    g_running.store(true);
}

TEST(WiredReceiver, TransientLinkLossRetriesUntilFreshSessionRecovers) {
    const auto result = run_runtime(true);
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_GE(runtime_connects.load(), 4) << "reconnect stopped after one immediate attempt";
    EXPECT_EQ(runtime_ciphers.load(), 2);
    const auto active = result.output.find("\"to_state\":\"active\"");
    ASSERT_NE(active, std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"to_state\":\"active\"", active + 1), std::string::npos)
        << result.output;
}

TEST(WiredReceiver, SilentPhoneIsReconnectedLikeALostLink) {
    runtime_drop_code = aa::ErrorCode::transport_peer_silent;
    const auto result = run_runtime(true);
    runtime_drop_code = aa::ErrorCode::transport_closed;
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_EQ(runtime_ciphers.load(), 2);
    EXPECT_NE(result.output.find("\"code\":\"transport_peer_silent\""), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"slowest_ping_ms\":-1"), std::string::npos) << result.output;
}

TEST(WiredReceiver, DefaultReconnectWindowSurvivesSlowUsbReenumeration) {
    runtime_reenumeration_delay = std::chrono::milliseconds{5'200};
    const auto result = run_runtime(true, 9'000);
    runtime_reenumeration_delay = std::chrono::milliseconds{0};

    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_EQ(runtime_ciphers.load(), 2);
    const auto active = result.output.find("\"to_state\":\"active\"");
    ASSERT_NE(active, std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"to_state\":\"active\"", active + 1), std::string::npos)
        << result.output;
}

void check_signal_interrupts_link_open(int attempt) {
    runtime_wait_on_open_attempt = attempt;
    {
        const std::lock_guard open_lock(runtime_open_wait_mutex);
        runtime_open_wait_started.store(false);
    }
    runtime_open_wait_cancelled.store(false);
    auto run = std::async(std::launch::async, [] { return run_runtime(false, 30'000); });
    const auto ready_by = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    {
        std::unique_lock open_lock(runtime_open_wait_mutex);
        while (!runtime_open_wait_started.load() &&
               std::chrono::steady_clock::now() < ready_by &&
               run.wait_for(std::chrono::milliseconds{0}) != std::future_status::ready) {
            runtime_open_wait_cv.wait_for(
                open_lock, std::chrono::milliseconds{10},
                [] { return runtime_open_wait_started.load(); });
        }
    }
    const bool waiting = runtime_open_wait_started.load();
    const auto sent = std::chrono::steady_clock::now();
    if (waiting) {
        EXPECT_EQ(::raise(SIGTERM), 0);
    } else {
        g_running.store(false);
    }
    const auto result = run.get();
    const auto elapsed = std::chrono::steady_clock::now() - sent;
    runtime_wait_on_open_attempt = 0;

    EXPECT_TRUE(waiting) << result.output;
    EXPECT_TRUE(runtime_open_wait_cancelled.load()) << result.output;
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_EQ(runtime_connects.load(), attempt);
    EXPECT_LT(elapsed, std::chrono::seconds{2});
}

TEST(WiredReceiver, ShutdownInterruptsAReconnectWaitingForReenumeration) {
    check_signal_interrupts_link_open(2);
}

TEST(WiredReceiver, ShutdownInterruptsStartupOpen) {
    check_signal_interrupts_link_open(1);
}

struct ProbeRun final {
    int code{-1};
    std::optional<aa::trust::WiredIdentity> candidate{};
    std::string calls{};
};

TEST(WiredReceiverUsbRecovery, EnrolProbeChild) {
    if (const char* child_root = std::getenv("AA_TEST_PROBE_ROOT")) {
        const std::filesystem::path root{child_root};
        runtime_fake_usb_from_attempt = 1;
        std::vector<std::string> args{"receiver", "--no-bus", "--managed-by", std::to_string(::getppid()),
            "--managed-enrol-probe", "--port", "1-2.1", "--store", (root / "approved.json").string()};
        if (std::getenv("AA_TEST_PROBE_RETURN_ONLY")) args.emplace_back("--return-only");
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        const int code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
        std::fflush(stdout);
        ::_exit(code);
    }
}

// Runs the probe worker in its own process on the fake USB phone, which is in
// accessory mode whenever libusb is opened, until it is reset.
void run_probe(ProbeRun& run, std::vector<std::string> variables = {}) {
    char directory[] = "/tmp/wired-probe-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto log_path = root / "usb.calls";
    int channel[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel), 0);
    variables.insert(variables.end(), {"AA_TEST_PROBE_ROOT=" + root.string(),
        "AA_FAKE_LIBUSB_LOG=" + log_path.string(), "AA_FAKE_LIBUSB_SCENARIO=unknown-accessory"});
    std::vector<char*> environment;
    for (char** entry = ::environ; *entry != nullptr; ++entry) environment.push_back(*entry);
    for (auto& variable : variables) environment.push_back(variable.data());
    environment.push_back(nullptr);
    std::string executable = "/proc/self/exe";
    std::string filter = "--gtest_filter=WiredReceiverUsbRecovery.EnrolProbeChild";
    char* child_argv[]{executable.data(), filter.data(), nullptr};
    std::fflush(nullptr);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        const int source = ::fcntl(channel[1], F_DUPFD_CLOEXEC, 10);
        if (source < 0 || ::dup2(source, 3) < 0) ::_exit(90);
        ::execve(executable.c_str(), child_argv, environment.data());
        ::_exit(91);
    }
    ::close(channel[1]);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    run.candidate = aa::tools::receive_enrol_candidate(channel[0]);
    ::close(channel[0]);
    std::ifstream log{log_path};
    run.calls = std::string{std::istreambuf_iterator<char>{log}, {}};
    std::filesystem::remove_all(root);
    ASSERT_TRUE(WIFEXITED(status)) << status;
    run.code = WEXITSTATUS(status);
}

// #539: the probe reports the refused phone first, then takes it out of
// accessory mode, so its car session is over when the probe has ended.
TEST(WiredReceiverUsbRecovery, EnrolProbeReturnsTheRefusedPhoneToPhoneMode) {
    ProbeRun run;
    run_probe(run);
    EXPECT_EQ(run.code, 3);
    ASSERT_TRUE(run.candidate);
    EXPECT_EQ(run.candidate->usb_serial, "TEST-SERIAL-OTHER");
    // One reset before the switch, one after the refusal.
    EXPECT_EQ(count_substr(run.calls, "libusb_reset_device"), 2U) << run.calls;
    EXPECT_LT(run.calls.find("libusb_control_transfer:53:0"), run.calls.rfind("libusb_reset_device")) << run.calls;
}

TEST(WiredReceiverUsbRecovery, ReturnOnlyResetsOnceAndNeverSwitches) {
    ProbeRun run;
    run_probe(run, {"AA_TEST_PROBE_RETURN_ONLY=1"});
    EXPECT_EQ(run.code, 0);
    EXPECT_FALSE(run.candidate);
    EXPECT_EQ(count_substr(run.calls, "libusb_reset_device"), 1U) << run.calls;
    EXPECT_EQ(run.calls.find("libusb_control_transfer:53:0"), std::string::npos) << run.calls;
}

// Review of #543: a reset cannot be interrupted, so none may start once the
// probe has been told to stop, even before the cancellation has spread.
TEST(WiredReceiverUsbRecovery, NoResetStartsOnceTheEnrolProbeIsToldToStop) {
    // Opens: before the first reset, to switch, to claim, before the return.
    for (const unsigned open : {1U, 4U}) {
        SCOPED_TRACE(open);
        ProbeRun run;
        run_probe(run, {"AA_FAKE_LIBUSB_SIGTERM_ON_OPEN=" + std::to_string(open)});
        EXPECT_GE(count_substr(run.calls, "libusb_open"), open) << run.calls;
        EXPECT_EQ(count_substr(run.calls, "libusb_reset_device"), open == 1 ? 0U : 1U) << run.calls;
    }
}

TEST(WiredReceiverUsbRecovery, FailedResetIsIssuedOnlyOnceAcrossReconnectAttempts) {
    char directory[] = "/tmp/wired-usb-reset-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto log_path = root / "usb.calls";
    ASSERT_EQ(::setenv("AA_FAKE_LIBUSB_SCENARIO", "reset-fails", 1), 0);
    ASSERT_EQ(::setenv("AA_FAKE_LIBUSB_LOG", log_path.c_str(), 1), 0);
    runtime_fake_usb_from_attempt = 2;
    runtime_extra_args = {"--reconnect-ms", "1500"};
    const auto result = run_runtime(false, 3'000);
    runtime_extra_args.clear();
    runtime_fake_usb_from_attempt = 0;
    ::unsetenv("AA_FAKE_LIBUSB_LOG");
    ::unsetenv("AA_FAKE_LIBUSB_SCENARIO");

    std::ifstream log{log_path};
    const std::string calls{std::istreambuf_iterator<char>{log}, {}};
    std::filesystem::remove_all(root);
    EXPECT_EQ(result.code, 1) << result.output;
    EXPECT_GE(runtime_connects.load(), 4);
    EXPECT_EQ(count_substr(calls, "libusb_reset_device"), 1U) << calls;
    EXPECT_EQ(count_substr(result.output, "\"detail\":\"aoa_reset\""), 2U) << result.output;
    EXPECT_NE(result.output.find("\"status\":\"issued\""), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"status\":\"transport_io\""), std::string::npos) << result.output;
    EXPECT_EQ(result.output.find("\"port\":\"1-2.1\""), std::string::npos) << result.output;
}

TEST(WiredReceiverUsbRecovery, PhoneStayingInAccessoryModeIsResetAgainAcrossReconnectSlices) {
    // One-second slices share the reset count and time (#505): resets at 0 s and 3 s.
    ASSERT_EQ(::setenv("AA_FAKE_LIBUSB_SCENARIO", "persistent-accessory", 1), 0);
    runtime_fake_usb_from_attempt = 2;
    runtime_extra_args = {"--reconnect-ms", "4500"};
    const auto result = run_runtime(false, 8'000);
    runtime_extra_args.clear();
    runtime_fake_usb_from_attempt = 0;
    ::unsetenv("AA_FAKE_LIBUSB_SCENARIO");

    EXPECT_EQ(result.code, 1) << result.output;
    EXPECT_EQ(count_substr(result.output, "\"status\":\"issued\""), 2U) << result.output;
    EXPECT_EQ(count_substr(result.output, "\"status\":\"ok\""), 2U) << result.output;
}

TEST(WiredReceiver, RequiredUsbSerialAdmitsTheSamePhoneAcrossReconnects) {
    // Given the qualification pin naming the attached phone's USB serial.
    runtime_extra_args = {"--require-usb-serial", "SYNTHETIC"};
    const auto result = run_runtime(true);
    runtime_extra_args.clear();
    // Then the run and its reconnect proceed as without the pin.
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_EQ(runtime_ciphers.load(), 2);
    EXPECT_EQ(result.output.find("phone_serial_mismatch"), std::string::npos) << result.output;
}

TEST(WiredReceiver, RequiredUsbSerialRefusesAnotherPhoneAtTheFirstLink) {
    // Given a pin for another phone than the one on the port.
    runtime_extra_args = {"--require-usb-serial", "OTHERPHONE9"};
    const auto result = run_runtime(false, 300, true);
    runtime_extra_args.clear();
    // Then the link is refused before any session (no cipher), with a named code.
    EXPECT_EQ(result.code, 3) << result.output;
    EXPECT_EQ(runtime_ciphers.load(), 0);
    EXPECT_NE(result.output.find("\"code\":\"phone_serial_mismatch\""), std::string::npos)
        << result.output;
    EXPECT_EQ(result.output.find("OTHERPHONE9"), std::string::npos) << "serial leaked to the log";
}

TEST(WiredReceiver, RequiredUsbSerialRefusesAPhoneSwappedInAtReconnect) {
    // Given the pinned phone at the first link and another phone at the reconnect.
    const aa::trust::WiredIdentity other{
        "04e8", "6860", "SWAPPED", "TEST", "TEST", "SWAPPED", "1-2.1"};
    runtime_reconnect_phone = aa::app::wired_phone_identity(other).value();
    runtime_extra_args = {"--require-usb-serial", "SYNTHETIC"};
    const auto result = run_runtime(true);
    runtime_extra_args.clear();
    runtime_reconnect_phone = {};
    // Then the reconnect is refused with the named code and the run fails.
    EXPECT_NE(result.code, 0) << result.output;
    EXPECT_EQ(runtime_ciphers.load(), 1);
    EXPECT_NE(result.output.find("\"code\":\"phone_serial_mismatch\""), std::string::npos)
        << result.output;
}

TEST(WiredReceiver, RequiredUsbSerialMustNotBeEmpty) {
    runtime_extra_args = {"--require-usb-serial", ""};
    const auto result = run_runtime(false, 300, true);
    runtime_extra_args.clear();
    EXPECT_EQ(result.code, 2) << result.output;
}

TEST(WiredReceiver, PermanentLinkLossExitsNonzeroWithinWiredRecoveryBudget) {
    runtime_extra_args = {"--reconnect-ms", "300"};
    const auto result = run_runtime(false, 2'000);
    runtime_extra_args.clear();

    EXPECT_EQ(result.code, 1) << "dead session returned clean success: " << result.output;
    EXPECT_GE(runtime_connects.load(), 2);
    EXPECT_EQ(runtime_ciphers.load(), 1);
    EXPECT_LT(result.elapsed, std::chrono::seconds{2});
    EXPECT_NE(result.output.find("\"to_state\":\"failed\""), std::string::npos) << result.output;
}

TEST(WiredReceiver, InvalidReconnectWindowIsAUsageError) {
    for (const auto *value : {"0", "-1", "120001", "5000ms", ""}) {
        SCOPED_TRACE(value);
        runtime_extra_args = {"--reconnect-ms", value};
        const auto result = run_runtime(false);
        runtime_extra_args.clear();
        EXPECT_EQ(result.code, 2);
        EXPECT_EQ(runtime_connects.load(), 0);
    }
}

TEST(WiredReceiver, ActiveFramesShutdownOrdersStopAndReset) {
    namespace faults = aa::trust::test::faults;
    for (const int stimulus : {0, SIGINT, SIGTERM}) {
        SCOPED_TRACE(stimulus == 0 ? "duration" : stimulus == SIGINT ? "SIGINT" : "SIGTERM");
        char directory[] = "/tmp/wired-shutdown-runtime-XXXXXX";
        const std::filesystem::path root{::mkdtemp(directory)};
        const auto path = root / "approved.json";
        aa::trust::ApprovedPhoneStore initial{path};
        ASSERT_TRUE(initial.load().has_value());
        const aa::trust::WiredIdentity identity{
            "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
        ASSERT_TRUE(initial.approve(aa::trust::TransportIdentity{identity}).has_value());
        const auto read_store = [&] {
            std::ifstream file(path);
            return std::string(std::istreambuf_iterator<char>{file}, {});
        };
        const auto store_before = read_store();
        // A rewrite is a new file moved into place, even with the same content.
        const auto store_inode = [&] {
            struct stat found{};
            EXPECT_EQ(::stat(path.c_str(), &found), 0);
            return std::pair{found.st_ino, found.st_ctim.tv_nsec};
        };
        const auto inode_before = store_inode();
        runtime_phone = aa::app::wired_phone_identity(identity).value();
        runtime_quiet = false;
        runtime_recovers = false;
        runtime_connects.store(0);
        runtime_ciphers.store(0);
        runtime_closed.store(false);
        g_running.store(true);
        ShutdownObservation observed;
        shutdown_observation = &observed;
        faults::arm(faults::Fault::none);
        std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
            "--video-socket", (root / "video").string(), "--input-socket", (root / "input").string(),
            "--duration-ms", stimulus == 0 ? "1000" : "0"};
        std::vector<char *> argv;
        argv.reserve(args.size());
        for (auto &arg : args) {
            argv.push_back(arg.data());
        }
        capture_receiver_stdout();
        const auto began = ShutdownObservation::Clock::now();
        int code = -1;
        std::thread receiver([&] {
            code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
        });
        std::atomic<bool> watchdog_fired{false};
        std::jthread watchdog([&](const std::stop_token &stop) {
            std::mutex mutex;
            std::condition_variable_any cv;
            std::unique_lock lock(mutex);
            cv.wait_for(lock, stop, std::chrono::seconds{5}, [] { return false; });
            if (!stop.stop_requested()) {
                watchdog_fired.store(true);
                g_running.store(false);
                const std::lock_guard state_lock(observed.state);
                observed.release_all();
            }
        });
        bool traffic = false;
        bool publication = false;
        bool cleanup = false;
        bool challenge = false;
        int signal_result = -1;
        {
            std::unique_lock lock(observed.state);
            traffic = observed.wait(lock, [&] { return observed.receive_held; });
            if (stimulus != 0 && traffic) {
                signal_result = ::pthread_kill(receiver.native_handle(), stimulus);
            }
            publication = observed.wait(lock, [&] { return observed.published; });
            observed.release_receive = true;
            observed.cv.notify_all();
            cleanup = observed.wait(lock, [&] { return observed.cleanup_held; });
            observed.release_main = true;
            observed.cv.notify_all();
            challenge = observed.wait(lock, [&] {
                return observed.main_attempt || observed.unprotected_stop;
            });
            observed.release_cleanup = true;
            observed.cv.notify_all();
        }
        receiver.join();
        const auto ended = ShutdownObservation::Clock::now();
        watchdog.request_stop();
        watchdog.join();
        const auto output = captured_receiver_stdout();
        faults::set_observer({});
        faults::disarm();
        shutdown_observation = nullptr;
        EXPECT_TRUE(traffic);
        EXPECT_TRUE(publication);
        EXPECT_TRUE(cleanup);
        EXPECT_TRUE(challenge);
        EXPECT_FALSE(observed.gate_failed);
        EXPECT_FALSE(watchdog_fired.load());
        if (stimulus == 0) {
            EXPECT_GE(observed.published_at - began, std::chrono::milliseconds{1000});
        } else {
            EXPECT_EQ(signal_result, 0);
        }
        EXPECT_EQ(observed.pings, 4);
        EXPECT_EQ(observed.replies, 4);
        EXPECT_EQ(observed.final_receives, 1);
        EXPECT_EQ(observed.resets, 1);
        EXPECT_TRUE(observed.reset_ok);
        EXPECT_EQ(observed.stops, 1);
        EXPECT_EQ(observed.joins, 1);
        EXPECT_NE(observed.reset_owner, observed.dispatcher);
        EXPECT_FALSE(observed.unprotected_stop) << "MAIN_STOP_WITHOUT_SESSION_MUTEX";
        if (observed.unprotected_stop) {
            EXPECT_TRUE(observed.unprotected_during_cleanup);
        } else {
            EXPECT_TRUE(observed.stop_owned) << "MAIN_STOP_WITHOUT_SESSION_MUTEX";
            const auto position = [&](const char *name, std::thread::id thread,
                                      std::size_t after = 0) {
                for (auto i = after; i < observed.trace.size(); ++i) {
                    if (observed.trace[i].name == name && observed.trace[i].thread == thread) {
                        return i;
                    }
                }
                return observed.trace.size();
            };
            const auto reset = position("reset", observed.reset_owner);
            const auto release = position("release", observed.reset_owner, reset + 1);
            const auto acquire = position("acquire", observed.dispatcher, release + 1);
            const auto stop = position("stop", observed.dispatcher, acquire + 1);
            const auto unlock = position("release", observed.dispatcher, stop + 1);
            const auto join = position("join", observed.dispatcher, unlock + 1);
            EXPECT_LT(reset, release);
            EXPECT_LT(release, acquire);
            EXPECT_LT(acquire, stop);
            EXPECT_LT(stop, unlock);
            EXPECT_LT(unlock, join);
            EXPECT_LT(join, observed.trace.size());
        }
        EXPECT_FALSE(observed.join_owned);
        EXPECT_LT(ended - observed.published_at, std::chrono::seconds{3});
        EXPECT_EQ(code, 0) << output;
        EXPECT_EQ(runtime_connects.load(), 1);
        EXPECT_EQ(runtime_ciphers.load(), 1);
        EXPECT_TRUE(runtime_closed.load());
        EXPECT_EQ(observed.post_close_io, 0);
        EXPECT_EQ(store_inode(), inode_before);
        EXPECT_EQ(read_store(), store_before);
        aa::trust::ApprovedPhoneStore persisted{path};
        EXPECT_TRUE(persisted.load().has_value());
        EXPECT_EQ(persisted.lookup(runtime_phone), aa::trust::Decision::approved);
        const auto active = output.find("\"to_state\":\"active\"");
        const auto stopping = output.find("\"to_state\":\"stopping\"", active);
        const auto disconnected = output.find("\"to_state\":\"disconnected\"", stopping);
        EXPECT_NE(active, std::string::npos) << output;
        EXPECT_NE(stopping, std::string::npos) << output;
        EXPECT_NE(disconnected, std::string::npos) << output;
        EXPECT_LT(active, stopping);
        EXPECT_LT(stopping, disconnected);
        EXPECT_EQ(output.find("\"to_state\":\"reconnecting\""), std::string::npos) << output;
        EXPECT_EQ(output.find("\"to_state\":\"failed\""), std::string::npos) << output;
        EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
        std::printf("G1 stimulus=%s pings=%d replies=%d final_receive=%d resets=%d "
                    "stop_owned=%d join_owned=%d gate_failed=%d watchdog=%d\n",
                    stimulus == 0 ? "duration" : stimulus == SIGINT ? "SIGINT" : "SIGTERM",
                    observed.pings, observed.replies, observed.final_receives, observed.resets,
                    observed.stop_owned, observed.join_owned, observed.gate_failed,
                    watchdog_fired.load());
        std::filesystem::remove_all(root);
    }
}

void check_forget_phone_during_session(bool reconnecting) {
    namespace bus = aa::ipc::dbus_adapter;
    namespace faults = aa::trust::test::faults;
    char directory[] = "/tmp/wired-revoke-runtime-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{path};
    ASSERT_TRUE(initial.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    const auto approved = initial.approve(aa::trust::TransportIdentity{identity});
    ASSERT_TRUE(approved.has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_quiet = !reconnecting;
    runtime_wait_on_open_attempt = reconnecting ? 2 : 0;
    runtime_open_wait_started.store(false);
    runtime_recovers = false;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    runtime_waiting.store(false);
    runtime_closed.store(false);
    g_running.store(true);
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
        "--video-socket", (root / "video").string(), "--input-socket", (root / "input").string(),
        "--duration-ms", "5000"};
    std::vector<char*> argv;
    argv.reserve(args.size());
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    std::vector<std::thread::id> mutations;
    faults::arm(faults::Fault::none);
    faults::set_observer([&] { mutations.push_back(std::this_thread::get_id()); });
    capture_receiver_stdout();
    int code = -1;
    std::thread::id dispatcher;
    std::thread receiver([&] {
        dispatcher = std::this_thread::get_id();
        code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    });
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token& stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{3}, [] { return false; });
        if (!stop.stop_requested()) {
            watchdog_fired.store(true);
            g_running.store(false);
        }
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    const auto waiting = [&] {
        return reconnecting ? runtime_open_wait_started.load() : runtime_waiting.load();
    };
    while (!waiting() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const bool was_waiting = waiting();
    auto client = bus::BusConnection::connect_session();
    aa::core::Result<bus::ParsedMessage> reply{aa::Error{aa::ErrorCode::internal}};
    bool registered = false;
    bool closed_at_reply = false;
    std::chrono::steady_clock::duration forget_elapsed{};
    if (client && was_waiting) {
        const aa::ipc::BusName consumer{"org.custom.AndroidAutoReceiverTest.Consumer"};
        const aa::ipc::BusName service{"org.custom.AndroidAutoReceiver"};
        auto named = client.value().request_name(consumer);
        auto owner = client.value().get_name_owner(service);
        if (named && owner) {
            bus::MessageWriter registration;
            registration.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                .interface_name("org.custom.AndroidAutoReceiver1").member("RegisterConsumer")
                .body_signature("s").put_string(consumer.value);
            auto serial = client.value().send_message(bus::MessageType::method_call, registration);
            if (serial) {
                auto result = client.value().await_reply(serial.value(), owner.value());
                registered = result && result.value().type == bus::MessageType::method_return;
            }
            if (registered) {
                bus::MessageWriter forget;
                forget.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                    .interface_name("org.custom.AndroidAutoReceiver1").member("ForgetPhone")
                    .body_signature("t").put_u64(approved.value().value);
                const auto began = std::chrono::steady_clock::now();
                auto sent = client.value().send_message(bus::MessageType::method_call, forget);
                if (sent) {
                    reply = client.value().await_reply(sent.value(), owner.value());
                    forget_elapsed = std::chrono::steady_clock::now() - began;
                    closed_at_reply = runtime_closed.load();
                }
            }
        }
    }
    if (!registered || !reply) {
        g_running.store(false);
    }
    receiver.join();
    watchdog.request_stop();
    watchdog.join();
    const auto output = captured_receiver_stdout();
    faults::set_observer({});
    faults::disarm();
    EXPECT_FALSE(watchdog_fired.load()) << output;
    runtime_wait_on_open_attempt = 0;
    runtime_quiet = false;
    EXPECT_TRUE(was_waiting);
    EXPECT_TRUE(registered);
    ASSERT_TRUE(reply.has_value()) << output;
    EXPECT_EQ(reply.value().type, bus::MessageType::error_reply);
    bus::Cursor external_error{reply.value().body};
    EXPECT_EQ(external_error.read_string().value(), aa::Error{aa::ErrorCode::helper_unavailable}.message());
    EXPECT_TRUE(closed_at_reply);
    EXPECT_EQ(code, 1) << output;
    if (reconnecting) {
        EXPECT_GE(runtime_connects.load(), 2);
        EXPECT_LT(forget_elapsed, std::chrono::seconds{2});
    } else {
        EXPECT_EQ(runtime_connects.load(), 1);
    }
    EXPECT_EQ(runtime_ciphers.load(), 1);
    EXPECT_NE(output.find("\"to_state\":\"failed\""), std::string::npos) << output;
    if (!reconnecting) {
        EXPECT_EQ(output.find("\"detail\":\"poll\""), std::string::npos) << output;
    }
    ASSERT_FALSE(mutations.empty());
    {
        const std::lock_guard lock(runtime_owner_mutex);
        // #90 review: the durable store write runs on WiredPhoneControl's
        // persistence thread, never on the session owner or the D-Bus dispatcher.
        for (const auto thread : mutations) {
            EXPECT_NE(thread, runtime_io_owner);
            EXPECT_NE(thread, dispatcher);
        }
    }
    aa::trust::ApprovedPhoneStore persisted{path};
    ASSERT_TRUE(persisted.load().has_value());
    EXPECT_EQ(persisted.lookup(runtime_phone), aa::trust::Decision::unknown);
    std::filesystem::remove_all(root);
}

TEST(WiredReceiver, ForgetPhoneUsesOwnerQueueAndDisconnectsQuietSession) {
    check_forget_phone_during_session(false);
}

TEST(WiredReceiver, ForgetPhoneCompletesDuringReconnectOpen) {
    check_forget_phone_during_session(true);
}

struct RequiredRun {
    int code{0};
    std::string output;
    std::chrono::steady_clock::duration elapsed{};
    int sends{0};
    int connects{0};
    bool watchdog_fired{false};
    bool negotiation_timeout{false};
};

RequiredRun run_required_mode(bool require_flag, bool attach_consumer,
                              std::int64_t duration_ms = 2500, bool start_hidden = false) {
    RequiredFailureObservation failure;
    required_failure_observation = &failure;
    char directory[] = "/tmp/wired-required-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore store{path};
    EXPECT_TRUE(store.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    EXPECT_TRUE(store.approve(aa::trust::TransportIdentity{identity}).has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_recovers = false;
    runtime_quiet = true;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    runtime_sends.store(0);
    g_running.store(true);
    const auto video_socket = root / "video";
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--no-bus", "--store",
                                  path.string(), "--video-socket", video_socket.string(),
                                  "--input-socket", (root / "input").string(), "--duration-ms",
                                  std::to_string(duration_ms)};
    if (start_hidden) args.erase(std::find(args.begin(), args.end(), "--no-bus"));
    if (require_flag) {
        args.push_back("--require-video-consumer");
    }
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    capture_receiver_stdout();
    const auto began = std::chrono::steady_clock::now();
    int code = -1;
    std::thread receiver([&] {
        code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    });
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{20}, [] { return false; });
        if (!stop.stop_requested()) {
            watchdog_fired.store(true);
            g_running.store(false);
        }
    });
    std::optional<aa::ipc::ControlBusClient> control;
    if (start_hidden) {
        const auto exercise = [&] {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
            do {
                auto client = aa::ipc::ControlBusClient::connect();
                if (client && client.value().get_state()) {
                    control.emplace(std::move(client.value()));
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            } while (std::chrono::steady_clock::now() < until);
            ASSERT_TRUE(control);
            ASSERT_TRUE(control->register_consumer(aa::ipc::BusName{"org.custom.HiddenStart"}));
            ASSERT_TRUE(control->set_screen_visible(false));
            std::this_thread::sleep_for(std::chrono::milliseconds{300});
            const auto state = control->get_state();
            ASSERT_TRUE(state);
            EXPECT_EQ(state.value().projection, aa::ipc::ProjectionState::stopped);
            EXPECT_EQ(runtime_sends.load(), 0);
            ASSERT_TRUE(control->start_projection());
        };
        exercise();
    }
    std::optional<aa::ipc::VideoConsumer> consumer;
    if (attach_consumer) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (!std::filesystem::exists(video_socket) &&
               std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        aa::core::Result<aa::ipc::VideoConsumer> client{aa::ipc::VideoConsumer{}};
        std::thread connector([&] {
            client = aa::ipc::connect_video_consumer(
                aa::ipc::VideoSocketPath{video_socket.string()},
                aa::ipc::VideoClientOptions{{}, aa::ipc::current_uid(),
                                            aa::core::Milliseconds{3000}});
        });
        connector.join();
        if (client.has_value()) {
            consumer.emplace(std::move(client.value()));
        }
    }
    receiver.join();
    const auto elapsed = std::chrono::steady_clock::now() - began;
    watchdog.request_stop();
    watchdog.join();
    auto output = captured_receiver_stdout();
    if (consumer.has_value()) {
        consumer.value().close();
    }
    std::filesystem::remove_all(root);
    runtime_quiet = false;
    required_failure_observation = nullptr;
    return {code, std::move(output), elapsed, runtime_sends.load(), runtime_connects.load(),
            watchdog_fired.load(), failure.negotiation_timeout};
}

TEST(WiredReceiver, HiddenStandaloneWaitsForStartBeforeNegotiatingWithoutConsumer) {
    const auto result = run_required_mode(true, false, 4000, true);
    EXPECT_GT(result.sends, 0) << result.output;
    EXPECT_FALSE(result.watchdog_fired);
}

TEST(WiredReceiver, RequiredVideoConsumerDefersUpstreamUntilProducerInstalled) {
    const auto withheld = run_required_mode(true, false);
    EXPECT_EQ(withheld.sends, 0)
        << "upstream protocol progressed before a video producer was installed: "
        << withheld.output;
    EXPECT_EQ(withheld.output.find("\"event\":\"active\""), std::string::npos) << withheld.output;

    const auto attached = run_required_mode(true, true);
    EXPECT_GT(attached.sends, 0)
        << "upstream did not proceed after a video producer was installed: " << attached.output;
}

TEST(WiredReceiver, RequiredVideoConsumerDurationStopIsCleanWithoutNegotiationFailure) {
    const auto withheld = run_required_mode(true, false, 2500);
    EXPECT_FALSE(withheld.watchdog_fired);
    EXPECT_EQ(withheld.code, 0) << withheld.output;
    EXPECT_FALSE(withheld.negotiation_timeout);
    EXPECT_GE(withheld.elapsed, std::chrono::milliseconds{2500});
    EXPECT_EQ(withheld.sends, 0) << withheld.output;
    EXPECT_EQ(withheld.output.find("\"event\":\"active\""), std::string::npos) << withheld.output;
    EXPECT_EQ(withheld.connects, 1) << "admission timeout reconnected/reset the budget";
    EXPECT_EQ(withheld.output.find("\"to_state\":\"failed\""), std::string::npos) << withheld.output;
    EXPECT_EQ(withheld.output.find("\"event\":\"err\""), std::string::npos) << withheld.output;
    EXPECT_LT(withheld.elapsed, std::chrono::milliseconds{2500 + 1500}) << withheld.output;
}

TEST(WiredReceiver, RequiredVideoConsumerNaturallyExpiresOriginal15SecondNegotiation) {
    // Given no consumer and a runtime longer than the unchanged negotiation phase.
    // When the actual main runs, only its owner tick may produce this failure.
    const auto withheld = run_required_mode(true, false, 19000);
    // Then cancellation, runtime expiry, reconnect and watchdog cannot count as proof.
    EXPECT_FALSE(withheld.watchdog_fired) << "NEGOTIATION_WATCHDOG_FIRED";
    EXPECT_EQ(withheld.code, 1) << withheld.output;
    EXPECT_EQ(withheld.sends, 0) << withheld.output;
    EXPECT_EQ(withheld.connects, 1);
    EXPECT_GE(withheld.elapsed, std::chrono::seconds{15});
    EXPECT_LT(withheld.elapsed, std::chrono::seconds{18});
    EXPECT_NE(withheld.output.find("\"to_state\":\"failed\""), std::string::npos) << withheld.output;
    EXPECT_TRUE(withheld.negotiation_timeout) << withheld.output;
    EXPECT_EQ(withheld.output.find("\"event\":\"active\""), std::string::npos) << withheld.output;
    EXPECT_EQ(withheld.output.find("\"to_state\":\"active\""), std::string::npos) << withheld.output;
    EXPECT_EQ(withheld.output.find("\"to_state\":\"reconnecting\""), std::string::npos) << withheld.output;
}

TEST(WiredReceiver, RequiredVideoConsumerRejectsAdmissionAfterRuntimeDeadline) {
    for (const auto edge : {DeadlineObservation::Edge::dispatch, DeadlineObservation::Edge::accepted}) {
        SCOPED_TRACE(edge == DeadlineObservation::Edge::dispatch ? "dispatch" : "accept/limits");
        DeadlineObservation observed{edge};
        deadline_observation = &observed;
        const auto result = run_required_mode(true, true, 1000);
        deadline_observation = nullptr;
        EXPECT_TRUE(observed.crossed);
        EXPECT_FALSE(result.watchdog_fired);
        EXPECT_EQ(result.code, 0) << result.output;
        EXPECT_EQ(result.sends, 0) << result.output;
        EXPECT_EQ(result.connects, 1);
        EXPECT_EQ(result.output.find("\"event\":\"video_accepted\""), std::string::npos)
            << "LATE_PRODUCER_INSTALLED: " << result.output;
        EXPECT_EQ(result.output.find("\"to_state\":\"active\""), std::string::npos) << result.output;
    }
}

TEST(WiredReceiver, RequiredVideoConsumerOwnerRejectsInitialVersionAfterRuntimeDeadline) {
    DeadlineObservation observed{DeadlineObservation::Edge::owner};
    deadline_observation = &observed;
    const auto result = run_required_mode(true, true, 1000);
    deadline_observation = nullptr;
    EXPECT_TRUE(observed.crossed);
    EXPECT_TRUE(observed.owner_done);
    EXPECT_FALSE(observed.gate_failed);
    EXPECT_FALSE(result.watchdog_fired);
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_EQ(result.connects, 1);
    EXPECT_NE(result.output.find("\"event\":\"video_accepted\""), std::string::npos) << result.output;
    EXPECT_EQ(result.sends, 0) << "OWNER_SENT_AFTER_RUNTIME_DEADLINE: " << result.output;
    EXPECT_EQ(result.output.find("\"to_state\":\"active\""), std::string::npos) << result.output;
}

TEST(WiredReceiver, DefaultModeWithoutConsumerStillNegotiates) {
    const auto headless = run_required_mode(false, false, 1500);
    EXPECT_GT(headless.sends, 0)
        << "default headless mode no longer sends upstream without a consumer: "
        << headless.output;
}

TEST(WiredReceiver, RequiredVideoConsumerForgetPhoneWhileGatedCompletesWithoutDeadlock) {
    namespace bus = aa::ipc::dbus_adapter;
    char directory[] = "/tmp/wired-required-revoke-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{path};
    ASSERT_TRUE(initial.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    const auto approved = initial.approve(aa::trust::TransportIdentity{identity});
    ASSERT_TRUE(approved.has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_quiet = true;
    runtime_recovers = false;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    runtime_sends.store(0);
    g_running.store(true);
    const auto video_socket = root / "video";
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
                                  "--video-socket", video_socket.string(),
                                  "--input-socket", (root / "input").string(),
                                  "--duration-ms", "5000", "--require-video-consumer"};
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    capture_receiver_stdout();
    int code = -1;
    std::thread receiver([&] {
        code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    });
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{4}, [] { return false; });
        if (!stop.stop_requested()) {
            watchdog_fired.store(true);
            g_running.store(false);
        }
    });
    const auto socket_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!std::filesystem::exists(video_socket) &&
           std::chrono::steady_clock::now() < socket_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    auto client = bus::BusConnection::connect_session();
    aa::core::Result<bus::ParsedMessage> reply{aa::Error{aa::ErrorCode::internal}};
    bool registered = false;
    if (client.has_value()) {
        const aa::ipc::BusName consumer{"org.custom.AndroidAutoReceiverTest.Consumer"};
        const aa::ipc::BusName service{"org.custom.AndroidAutoReceiver"};
        auto owner = client.value().get_name_owner(service);
        const auto owner_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (!owner.has_value() && std::chrono::steady_clock::now() < owner_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            owner = client.value().get_name_owner(service);
        }
        auto named = client.value().request_name(consumer);
        if (named.has_value() && owner.has_value()) {
            bus::MessageWriter registration;
            registration.destination(service.value)
                .path("/org/custom/AndroidAutoReceiver")
                .interface_name("org.custom.AndroidAutoReceiver1")
                .member("RegisterConsumer")
                .body_signature("s")
                .put_string(consumer.value);
            auto serial = client.value().send_message(bus::MessageType::method_call, registration);
            if (serial.has_value()) {
                auto result = client.value().await_reply(serial.value(), owner.value());
                registered = result.has_value() &&
                             result.value().type == bus::MessageType::method_return;
            }
            if (registered) {
                bus::MessageWriter forget;
                forget.destination(service.value)
                    .path("/org/custom/AndroidAutoReceiver")
                    .interface_name("org.custom.AndroidAutoReceiver1")
                    .member("ForgetPhone")
                    .body_signature("t")
                    .put_u64(approved.value().value);
                auto sent = client.value().send_message(bus::MessageType::method_call, forget);
                if (sent.has_value()) {
                    reply = client.value().await_reply(sent.value(), owner.value());
                }
            }
        }
    }
    if (!registered || !reply.has_value()) {
        g_running.store(false);
    }
    receiver.join();
    watchdog.request_stop();
    watchdog.join();
    const auto output = captured_receiver_stdout();
    EXPECT_FALSE(watchdog_fired.load()) << "ForgetPhone deadlocked while admission was gated: "
                                        << output;
    EXPECT_TRUE(registered);
    ASSERT_TRUE(reply.has_value()) << output;
    EXPECT_EQ(reply.value().type, bus::MessageType::error_reply);
    bus::Cursor external_error{reply.value().body};
    EXPECT_EQ(external_error.read_string().value(), aa::Error{aa::ErrorCode::helper_unavailable}.message());
    aa::trust::ApprovedPhoneStore persisted{path};
    ASSERT_TRUE(persisted.load().has_value());
    EXPECT_EQ(persisted.lookup(runtime_phone), aa::trust::Decision::unknown)
        << "consent bypass: ForgetPhone did not revoke while admission was gated";
    std::filesystem::remove_all(root);
    runtime_quiet = false;
}

TEST(WiredReceiver, InitialConfigIdrReachesConsumerExactlyWithFollowingNonIdr) {
    ReceiverLogScope logging{g_running};
    namespace p = aa::protocol;
    namespace tr = aa::transport;
    aa::session::test::MapTrustStore trust;
    const aa::trust::PhoneIdentity phone{"synthetic-idr-peer"};
    trust.set(phone, aa::trust::Decision::approved);
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    std::vector<std::string> logs;
    VideoOutlet video{[&](const std::string &line) { logs.push_back(line); }};
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    video.install(std::move(pair.value().producer));
    ConcreteAudioRenderWorker audio{pcm_router_config(), [](const auto &config) {
        return aa::audio::detail::open_router_with_sink_for_test(
            config, std::make_unique<ReceiverProfileSink>());
    }};
    ASSERT_TRUE(audio.ready());
    aa::app::WiredSession session{{trust, clock, diagnostics}};
    ASSERT_TRUE(session.configure(
        service_descriptors(aa::input::CapabilityDescriptor::bench_defaults())));
    ASSERT_TRUE(register_av_sinks(session, video, audio));
    session.attach_transport(&transport);
    auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
    auto *cipher = owned.get();
    session.attach_cipher(std::move(owned));
    wiredtest::walk_auth(session, transport);
    ASSERT_TRUE(session.authenticated());
    ASSERT_TRUE(session.announce_services());
    const auto receive = [&](std::vector<std::byte> payload) -> aa::core::Result<bool> {
        auto frames = tr::encode_message({99, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        if (!frames) {
            return frames.error();
        }
        for (auto &frame : frames.value()) {
            transport.push_inbound(std::move(frame));
        }
        return session.poll_transport();
    };
    ASSERT_TRUE(receive(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value()));
    ASSERT_TRUE(receive(p::encode(p::AvSinkStart{-7, 0}).value()));
    auto config = std::vector<std::byte>{std::byte{0}, std::byte{1}, std::byte{0},
                                         std::byte{0}, std::byte{0}, std::byte{1},
                                         std::byte{0x67}, std::byte{0x42}};
    ASSERT_TRUE(receive(config));
    std::vector<std::byte> idr(10, std::byte{0x55});
    idr[0] = idr[1] = std::byte{0};
    idr.insert(idr.end(), wiredtest::kVideoIdr.begin(), wiredtest::kVideoIdr.end());
    clock.set(aa::core::Nanoseconds{987654});
    ASSERT_TRUE(receive(idr));
    ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
    const auto &unit = pair.value().consumer.access_unit();
    EXPECT_EQ(unit.timestamp_ns, 987654U);
    EXPECT_TRUE(unit.idr);
    std::vector<std::uint8_t> expected;
    for (auto it = config.begin() + 2; it != config.end(); ++it) {
        expected.push_back(std::to_integer<std::uint8_t>(*it));
    }
    for (const auto byte : wiredtest::kVideoIdr) {
        expected.push_back(std::to_integer<std::uint8_t>(byte));
    }
    EXPECT_EQ(unit.payload, expected);
    auto non_idr = idr;
    non_idr[14] = std::byte{0x41};
    for (std::uint64_t follow = 1; follow <= 3; ++follow) {
        clock.set(aa::core::Nanoseconds{static_cast<std::int64_t>(987654 + follow * 100)});
        ASSERT_TRUE(receive(non_idr));
        ASSERT_TRUE(pair.value().consumer.receive(Milliseconds{500}));
        const auto &next = pair.value().consumer.access_unit();
        EXPECT_EQ(next.timestamp_ns, 987654U + follow * 100U);
        EXPECT_FALSE(next.idr);
        EXPECT_FALSE(next.payload.empty());
    }
    video.close();
}

std::int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::unique_ptr<wiredtest::FakeHandshakeCipher> active_test_cipher() {
    auto cipher = std::make_unique<wiredtest::FakeHandshakeCipher>();
    (void)cipher->step_handshake();
    (void)cipher->step_handshake();
    return cipher;
}

std::vector<std::byte> av_data_message(std::uint64_t peer_timestamp,
                                       const std::vector<std::byte> &media) {
    std::vector<std::byte> payload{std::byte{0}, std::byte{0}};
    for (int shift = 56; shift >= 0; shift -= 8) {
        payload.push_back(static_cast<std::byte>((peer_timestamp >> shift) & 0xffU));
    }
    payload.insert(payload.end(), media.begin(), media.end());
    return payload;
}

struct ReceiverRunGuard {
    std::thread worker;
    ReceiverRunGuard() = default;
    ~ReceiverRunGuard() {
        if (worker.joinable()) {
            g_running.store(false);
            worker.join();
        }
    }
    ReceiverRunGuard(const ReceiverRunGuard &) = delete;
    ReceiverRunGuard &operator=(const ReceiverRunGuard &) = delete;
};

struct StdoutCaptureGuard {
    std::string output;
    bool released = false;
    StdoutCaptureGuard() { capture_receiver_stdout(); }
    ~StdoutCaptureGuard() {
        if (!released) {
            auto text = captured_receiver_stdout();
            if (testing::Test::HasFailure()) {
                std::fputs(text.c_str(), stdout);
            }
        }
    }
    std::string release() {
        released = true;
        output = captured_receiver_stdout();
        return output;
    }
    StdoutCaptureGuard(const StdoutCaptureGuard &) = delete;
    StdoutCaptureGuard &operator=(const StdoutCaptureGuard &) = delete;
};

TEST(WiredReceiver, StandaloneNavigationClearsOnUnplugWhileStillReconnecting) {
    namespace p = aa::protocol;
    char directory[] = "/tmp/wired-focus-XXXXXX";
    ASSERT_NE(::mkdtemp(directory), nullptr);
    const std::filesystem::path root{directory};
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            admission_link_state.reset();
            std::filesystem::remove_all(root);
        }
    } cleanup{root};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore store{path};
    ASSERT_TRUE(store.load());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    ASSERT_TRUE(store.approve(aa::trust::TransportIdentity{identity}));
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    g_running.store(true);
    auto state = std::make_shared<AdmissionState>();
    admission_link_state = state;
    state->inbound = {
        wiredtest::control_frame(p::encode(p::VersionResponse{1, 6, 0}).value()),
        wiredtest::control_frame(p::encode(p::EncapsulatedSsl{{std::byte{1}}}).value()),
        wiredtest::discovery_request_frame(), wiredtest::open_request_frame(99),
        wiredtest::encrypted_control_frame({std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}})};
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
        "--video-socket", (root / "video").string(), "--input-socket", (root / "input").string(),
        "--duration-ms", "8000"};
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    StdoutCaptureGuard capture;
    ReceiverRunGuard guard;
    guard.worker = std::thread([&] { (void)wired_receiver_main(static_cast<int>(argv.size()), argv.data()); });
    {
        std::unique_lock lock(state->mutex);
        ASSERT_TRUE(state->cv.wait_for(lock, std::chrono::seconds{3}, [&] {
            return state->served == state->inbound.size();
        }));
    }
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(aa::ipc::BusName{"org.custom.NavigationTest"}));
    const auto observed_by = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    auto before = client.value().get_navigation_focus();
    while (before && before.value().at("phone_request") == "none" &&
           std::chrono::steady_clock::now() < observed_by) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        before = client.value().get_navigation_focus();
    }
    ASSERT_TRUE(before);
    ASSERT_EQ(before.value().at("phone_request"), "request");
    ASSERT_TRUE(client.value().set_navigation_focus("head_unit"));
    {
        std::lock_guard lock(state->mutex);
        state->closed = true;
        state->cv.notify_all();
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (runtime_connects.load() < 2 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    ASSERT_GE(runtime_connects.load(), 2);
    const auto retired = client.value().get_navigation_focus();
    ASSERT_TRUE(retired);
    EXPECT_EQ(retired.value().at("holder"), "head_unit");
    EXPECT_EQ(retired.value().at("phone_request"), "none");
    EXPECT_NE(retired.value().at("sequence"), before.value().at("sequence"));
}

TEST(WiredReceiver, RequiredVideoConsumerAdmissionDeliversSoleInitialConfigIdr) {
    namespace p = aa::protocol;
    namespace tr = aa::transport;
    char directory[] = "/tmp/wired-gate-deliver-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto store_path = root / "approved.json";
    aa::trust::ApprovedPhoneStore store{store_path};
    ASSERT_TRUE(store.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    ASSERT_TRUE(store.approve(aa::trust::TransportIdentity{identity}).has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_recovers = false;
    runtime_quiet = false;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    runtime_sends.store(0);
    g_running.store(true);
    auto state = std::make_shared<AdmissionState>();
    admission_link_state = state;
    struct AdmissionStateReset {
        ~AdmissionStateReset() { admission_link_state.reset(); }
    } admission_reset;
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--no-bus", "--store",
        store_path.string(), "--video-socket", (root / "video").string(), "--input-socket",
        (root / "input").string(), "--duration-ms", "6000", "--require-video-consumer"};
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    StdoutCaptureGuard capture;
    int code = -1;
    ReceiverRunGuard guard;
    guard.worker =
        std::thread([&] { code = wired_receiver_main(static_cast<int>(argv.size()), argv.data()); });
    {
        std::unique_lock lock(state->mutex);
        ASSERT_TRUE(state->cv.wait_for(lock, std::chrono::seconds{3},
                                       [&] { return state->created; }))
            << "LINK_NEVER_CREATED";
    }
    auto cipher = active_test_cipher();
    const auto push_plain = [&](const std::vector<std::byte> &frame) {
        const std::lock_guard lock(state->mutex);
        state->inbound.push_back(frame);
        state->cv.notify_all();
    };
    const auto push_media = [&](std::vector<std::byte> payload) {
        auto frames = tr::encode_message(
            {std::uint8_t{99}, tr::MessageKind::specific, std::move(payload)},
            tr::Encryption::encrypted, cipher.get());
        ASSERT_TRUE(frames.has_value());
        const std::lock_guard lock(state->mutex);
        for (auto &frame : frames.value()) {
            state->inbound.push_back(std::move(frame));
        }
        state->cv.notify_all();
    };
    const std::vector<std::byte> config_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                             std::byte{0x01}, std::byte{0x67}, std::byte{0x42}};
    const std::vector<std::byte> idr_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                          std::byte{0x01}, std::byte{0x65}, std::byte{0x88}};
    const std::vector<std::byte> p_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                        std::byte{0x01}, std::byte{0x41}, std::byte{0x10}};
    std::vector<std::byte> config_message{std::byte{0x00}, std::byte{0x01}};
    config_message.insert(config_message.end(), config_body.begin(), config_body.end());
    const std::int64_t t_push_ns = steady_ns();
    push_plain(wiredtest::control_frame(
        aa::protocol::encode(aa::protocol::VersionResponse{1, 6, 0}).value()));
    push_plain(wiredtest::control_frame(
        aa::protocol::encode(aa::protocol::EncapsulatedSsl{{std::byte{1}}}).value()));
    push_plain(wiredtest::discovery_request_frame());
    push_plain(wiredtest::open_request_frame(99));
    push_media(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
    push_media(p::encode(p::AvSinkStart{-7, 0}).value());
    push_media(config_message);
    push_media(av_data_message(0x1111, idr_body));
    push_media(av_data_message(0x2222, p_body));
    push_media(av_data_message(0x3333, p_body));
    std::size_t pushed = 0;
    {
        std::lock_guard lock(state->mutex);
        pushed = state->inbound.size();
    }
    {
        std::unique_lock lock(state->mutex);
        (void)state->cv.wait_for(lock, std::chrono::milliseconds{700},
                                 [&] { return state->served >= pushed; });
    }
    auto connected = aa::ipc::connect_video_consumer(
        aa::ipc::VideoSocketPath{(root / "video").string()},
        aa::ipc::VideoClientOptions{{}, aa::ipc::current_uid(), aa::core::Milliseconds{3000}});
    ASSERT_TRUE(connected.has_value()) << aa::to_string(connected.error().code());
    const auto first = connected.value().receive(Milliseconds{3000});
    ASSERT_TRUE(first.has_value()) << "SOLE_INITIAL_CONFIG_IDR_NEVER_REACHED_CONSUMER: "
                                   << aa::to_string(first.error().code());
    ASSERT_EQ(first.value(), aa::ipc::ReceiveStatus::complete);
    const auto &unit = connected.value().access_unit();
    EXPECT_EQ(unit.frame, 1U);
    EXPECT_TRUE(unit.idr);
    std::vector<std::uint8_t> expected;
    expected.reserve(config_body.size() + idr_body.size());
    for (const auto byte : config_body) {
        expected.push_back(std::to_integer<std::uint8_t>(byte));
    }
    for (const auto byte : idr_body) {
        expected.push_back(std::to_integer<std::uint8_t>(byte));
    }
    EXPECT_EQ(unit.payload, expected);
    std::vector<std::uint8_t> p_frame;
    p_frame.reserve(p_body.size());
    for (const auto byte : p_body) {
        p_frame.push_back(std::to_integer<std::uint8_t>(byte));
    }
    const std::int64_t t_recv_ns = steady_ns();
    EXPECT_GE(unit.timestamp_ns, static_cast<std::uint64_t>(t_push_ns));
    EXPECT_LE(unit.timestamp_ns, static_cast<std::uint64_t>(t_recv_ns));
    for (int follow = 0; follow < 2; ++follow) {
        const auto step = connected.value().receive(Milliseconds{3000});
        ASSERT_TRUE(step.has_value());
        ASSERT_EQ(step.value(), aa::ipc::ReceiveStatus::complete);
        EXPECT_FALSE(connected.value().access_unit().idr);
        EXPECT_EQ(connected.value().access_unit().payload, p_frame);
    }
    g_running.store(false);
    guard.worker.join();
    const auto output = capture.release();
    admission_link_state.reset();
    EXPECT_EQ(code, 0) << output;
    EXPECT_EQ(runtime_connects.load(), 1) << output;
    const auto ready_at = output.find("\"event\":\"ready\"");
    const auto accepted_at = output.find("\"event\":\"video_accepted\"");
    ASSERT_NE(accepted_at, std::string::npos) << output;
    EXPECT_NE(ready_at, std::string::npos) << output;
    EXPECT_LT(ready_at, accepted_at) << "ready must be infrastructure readiness, pre-gate: "
                                     << output;
    EXPECT_NE(output.find("\"to_state\":\"active\""), std::string::npos) << output;
    std::filesystem::remove_all(root);
}

// #228: the receiver as started by default holds every video unit for the
// playout depth before its consumer sees it, and releases it on the outlet's
// own timer (no checkpoint runs, no further input arrives). --video-delay-ms 0
// is the control: the same units arrive well inside the hold.
TEST(WiredReceiver, DefaultReceiverHoldsVideoForTheWiredPlayoutDepth) {
    namespace p = aa::protocol;
    namespace tr = aa::transport;
    const auto depth = std::chrono::nanoseconds{aa::audio::kWiredPlayoutDepth.count};
    for (const bool held : {true, false}) {
        SCOPED_TRACE(held);
        char directory[] = "/tmp/wired-hold-XXXXXX";
        const std::filesystem::path root{::mkdtemp(directory)};
        const auto store_path = root / "approved.json";
        aa::trust::ApprovedPhoneStore store{store_path};
        ASSERT_TRUE(store.load().has_value());
        const aa::trust::WiredIdentity identity{
            "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
        ASSERT_TRUE(store.approve(aa::trust::TransportIdentity{identity}).has_value());
        runtime_phone = aa::app::wired_phone_identity(identity).value();
        runtime_recovers = false;
        runtime_quiet = false;
        runtime_connects.store(0);
        runtime_ciphers.store(0);
        runtime_sends.store(0);
        g_running.store(true);
        auto state = std::make_shared<AdmissionState>();
        admission_link_state = state;
        struct AdmissionStateReset {
            ~AdmissionStateReset() { admission_link_state.reset(); }
        } admission_reset;
        std::vector<std::string> args{"receiver", "--port", "1-2.1", "--no-bus", "--store",
            store_path.string(), "--video-socket", (root / "video").string(), "--input-socket",
            (root / "input").string(), "--duration-ms", "8000"};
        if (!held) { args.insert(args.end(), {"--video-delay-ms", "0"}); }
        std::vector<char *> argv;
        argv.reserve(args.size());
        for (auto &arg : args) { argv.push_back(arg.data()); }
        StdoutCaptureGuard capture;
        int code = -1;
        ReceiverRunGuard guard;
        guard.worker = std::thread(
            [&] { code = wired_receiver_main(static_cast<int>(argv.size()), argv.data()); });
        {
            std::unique_lock lock(state->mutex);
            ASSERT_TRUE(state->cv.wait_for(lock, std::chrono::seconds{3}, [&] { return state->created; }));
        }
        auto cipher = active_test_cipher();
        const auto push_plain = [&](const std::vector<std::byte> &frame) {
            const std::lock_guard lock(state->mutex);
            state->inbound.push_back(frame);
            state->cv.notify_all();
        };
        const auto push_media = [&](std::vector<std::byte> payload) {
            auto frames = tr::encode_message(
                {std::uint8_t{99}, tr::MessageKind::specific, std::move(payload)},
                tr::Encryption::encrypted, cipher.get());
            ASSERT_TRUE(frames.has_value());
            const std::lock_guard lock(state->mutex);
            for (auto &frame : frames.value()) { state->inbound.push_back(std::move(frame)); }
            state->cv.notify_all();
        };
        const auto unit = [](std::byte type) {
            return std::vector<std::byte>{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                          type, std::byte{0x88}};
        };
        std::vector<std::byte> config_message{std::byte{0x00}, std::byte{0x01}};
        for (const auto byte : unit(std::byte{0x67})) { config_message.push_back(byte); }
        auto connected = aa::ipc::connect_video_consumer(
            aa::ipc::VideoSocketPath{(root / "video").string()},
            aa::ipc::VideoClientOptions{{}, aa::ipc::current_uid(), aa::core::Milliseconds{3000}});
        ASSERT_TRUE(connected.has_value());
        push_plain(wiredtest::control_frame(p::encode(p::VersionResponse{1, 6, 0}).value()));
        push_plain(wiredtest::control_frame(p::encode(p::EncapsulatedSsl{{std::byte{1}}}).value()));
        push_plain(wiredtest::discovery_request_frame());
        push_plain(wiredtest::open_request_frame(99));
        push_media(p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
        push_media(p::encode(p::AvSinkStart{-7, 0}).value());
        push_media(config_message);
        push_media(av_data_message(0x1111, unit(std::byte{0x65})));
        const auto receive = [&]() -> bool {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
            while (std::chrono::steady_clock::now() < deadline) {
                const auto status = connected.value().receive(Milliseconds{500});
                if (!status.has_value()) { return false; }
                if (status.value() == aa::ipc::ReceiveStatus::complete) { return true; }
            }
            return false;
        };
        ASSERT_TRUE(receive());
        // From here the owner's checkpoint is silent.
        {
            const std::lock_guard lock(state->mutex);
            state->checkpoints = false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        std::chrono::nanoseconds fastest = std::chrono::seconds{9};
        for (int frame = 0; frame < 5; ++frame) {
            const auto pushed = std::chrono::steady_clock::now();
            push_media(av_data_message(0x2222U + static_cast<std::uint64_t>(frame), unit(std::byte{0x41})));
            ASSERT_TRUE(receive()) << frame;
            fastest = std::min<std::chrono::nanoseconds>(fastest, std::chrono::steady_clock::now() - pushed);
        }
        if (held) {
            EXPECT_GE(fastest, depth); // never early, whatever the host does
            EXPECT_LT(fastest, depth + std::chrono::milliseconds{50});
        } else {
            EXPECT_LT(fastest, depth);
        }
        g_running.store(false);
        {
            const std::lock_guard lock(state->mutex);
            state->closed = true;
            state->cv.notify_all();
        }
        guard.worker.join();
        (void)capture.release();
        std::filesystem::remove_all(root);
    }
}

struct RenderGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool released = false;
    bool fail_write = false;
    bool fail_drain = false;
    bool timed_out = false;
    std::chrono::milliseconds write_timeout{2000};
    std::size_t writes = 0;
    std::size_t drains = 0;
    std::size_t destroyed = 0;
    std::vector<std::vector<std::byte>> pcm;
    std::vector<aa::core::Nanoseconds> timestamps;
    std::vector<std::thread::id> threads;
    std::optional<std::chrono::milliseconds> first_write_delay;
    bool fail_first_write = false; // after first_write_delay, as a sink write timeout
    std::vector<std::int64_t> entered_ns;
    std::vector<std::int64_t> completed_ns;
    std::vector<std::size_t> completed_writes; // 1-based write number of each success
    std::function<std::int64_t()> clock; // the output clock: what is stamped before it is not heard
    std::vector<std::int64_t> clock_ns;
    void release() {
        std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }
    bool wait_writes(std::size_t count) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds{2}, [&] { return writes >= count; });
    }
};

class GatedRenderSink final : public aa::audio::detail::ObservedAudioSink {
  public:
    explicit GatedRenderSink(std::shared_ptr<RenderGate> gate) : gate_(std::move(gate)) {}
    ~GatedRenderSink() override {
        std::lock_guard lock(gate_->mutex);
        ++gate_->destroyed;
        gate_->threads.push_back(std::this_thread::get_id());
    }
    aa::core::Result<void> write(const aa::audio::MixedChunk &chunk) override {
        std::unique_lock lock(gate_->mutex);
        const auto index = ++gate_->writes;
        gate_->pcm.emplace_back(chunk.pcm.begin(), chunk.pcm.end());
        gate_->timestamps.push_back(chunk.timestamp);
        if (gate_->clock) { gate_->clock_ns.push_back(gate_->clock()); }
        gate_->threads.push_back(std::this_thread::get_id());
        gate_->cv.notify_all();
        gate_->entered_ns.push_back(steady_ns());
        if (gate_->first_write_delay && gate_->writes == 1) {
            gate_->cv.wait_until(lock, std::chrono::steady_clock::now() + *gate_->first_write_delay,
                                [&] { return gate_->released; });
            gate_->released = true;
            if (gate_->fail_first_write) { return aa::Error{aa::ErrorCode::timeout}; }
        } else if (!gate_->cv.wait_for(lock, gate_->write_timeout, [&] { return gate_->released; })) {
            gate_->timed_out = true;
            return aa::Error{aa::ErrorCode::timeout};
        }
        if (gate_->fail_write) { return aa::Error{aa::ErrorCode::timeout}; }
        gate_->completed_ns.push_back(steady_ns());
        gate_->completed_writes.push_back(index);
        gate_->cv.notify_all();
        return {};
    }
    aa::core::Result<void> drain(aa::core::Milliseconds) override {
        std::lock_guard lock(gate_->mutex);
        ++gate_->drains;
        gate_->threads.push_back(std::this_thread::get_id());
        if (gate_->fail_drain) { return aa::Error{aa::ErrorCode::timeout}; }
        return {};
    }
    aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    aa::audio::RenderBarrierStats render_stats() const override { return {}; }
  private:
    std::shared_ptr<RenderGate> gate_;
};

ConcreteAudioRenderWorker::OpenRouter gated_router(const std::shared_ptr<RenderGate> &gate) {
    return [gate](const auto &config) {
        {
            std::lock_guard lock(gate->mutex);
            gate->threads.push_back(std::this_thread::get_id());
        }
        return aa::audio::detail::open_router_with_sink_for_test(
            config, std::make_unique<GatedRenderSink>(gate));
    };
}

TEST(WiredReceiver, WorkerFirstFailureContextFreezesRenderAndSubmitIdentityThroughFinish) {
    ReceiverLogScope logging{g_running};
    static_assert(std::is_trivially_copyable_v<WorkerQueueObservation>);
    static_assert(std::is_trivially_copyable_v<WorkerSuccessfulStep>);
    static_assert(std::is_trivially_copyable_v<WorkerAdmission>);
    static_assert(std::is_trivially_copyable_v<WorkerIdleObservation>);
    static_assert(std::is_trivially_copyable_v<WorkerFailureObservation>);
    std::cout << "WORKER_RECORD_BYTES queue=" << sizeof(WorkerQueueObservation)
              << " success=" << sizeof(WorkerSuccessfulStep)
              << " admission=" << sizeof(WorkerAdmission)
              << " idle=" << sizeof(WorkerIdleObservation)
              << " failure=" << sizeof(WorkerFailureObservation) << '\n';
    for (const bool negative : {false, true}) {
        SCOPED_TRACE(negative);
        auto gate = std::make_shared<RenderGate>();
        ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(960, std::byte{1});
        ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 11, 7}));
        ASSERT_TRUE(gate->wait_writes(1));
        ASSERT_TRUE(audio.submit({{role, 2, {negative ? -1LL : 0LL}}, pcm}, {role, 0, 12, 7}));
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_TRUE(audio.failure());
        EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::invalid_argument);
        const auto frozen = audio.failure_context();
        ASSERT_TRUE(frozen);
        EXPECT_GT(frozen->latched_at.count, 0);
        EXPECT_EQ(frozen->origin, negative ? AudioFailureOrigin::router_submit : AudioFailureOrigin::render_step);
        ASSERT_TRUE(frozen->parent);
        EXPECT_EQ(frozen->parent->delivery, (aa::channels::AvDeliveryId{role, 0, 12, 7}));
        EXPECT_EQ(frozen->parent->message_sequence, 2U);
        EXPECT_EQ(frozen->parent->original_scheduled.count, negative ? -1 : 0);
        ASSERT_TRUE(frozen->worker.admission);
        EXPECT_EQ(frozen->worker.admission->parent.delivery, frozen->parent->delivery);
        EXPECT_EQ(frozen->worker.admission->disposition, IdleDisposition::absent);
        EXPECT_TRUE(frozen->worker.admission->queue.in_flight);
        EXPECT_EQ(frozen->worker.admission->queue.queued_by_role[0], 1U);
        EXPECT_EQ(frozen->worker.queue.queued_by_role[0], 1U);
        EXPECT_FALSE(frozen->worker.queue.in_flight);
        ASSERT_TRUE(frozen->worker.last_completion);
        ASSERT_TRUE(frozen->worker.last_success);
        EXPECT_LE(frozen->worker.last_completion->completed, frozen->worker.last_success->returned_at);
        EXPECT_LE(frozen->worker.last_success->returned_at, frozen->worker.last_success->reconciled_at);
        if (negative) {
            EXPECT_FALSE(frozen->router);
        } else {
            ASSERT_TRUE(frozen->router);
            EXPECT_EQ(frozen->router->reason, aa::audio::RenderFailureReason::late);
            EXPECT_EQ(frozen->router->entry_cursor, 240U);
            EXPECT_EQ(frozen->router->intended, -48000);
        }
        const auto json = audio_failure_json(*frozen);
        if (!negative) {
            EXPECT_NE(json.find("\"start\":null"), std::string::npos);
            EXPECT_NE(json.find("\"raw_gap\":null"), std::string::npos);
            EXPECT_NE(json.find("\"now_ns\":null"), std::string::npos);
            EXPECT_NE(json.find("\"effective_backpressure\":null"), std::string::npos);
            EXPECT_NE(json.find("\"effective_idle\":null"), std::string::npos);
        }
        const auto event = audio_failure_event_json("audio_sink_failure", audio.failure()->code(), frozen);
        EXPECT_NE(event.find("\"audio_failure\":" + json), std::string::npos);
        audio.invalidate(role, 1);
        EXPECT_FALSE(audio.submit({{role, 99, {0}}, pcm}, {role, 1, 99, 7}));
        ASSERT_FALSE(audio.finish());
        ASSERT_TRUE(audio.failure_context());
        EXPECT_EQ(audio_failure_json(*audio.failure_context()), json);
        EXPECT_EQ(audio_failure_json(*frozen), json);
        const auto finish = audio_failure_event_json("audio_finish", audio.failure()->code(), audio.failure_context());
        EXPECT_NE(finish.find("\"audio_failure\":" + json), std::string::npos);
        EXPECT_EQ(gate->writes, 1U);
        EXPECT_FALSE(gate->timed_out);
    }
}

TEST(WiredReceiver, WorkerSinkTimeoutContextPreservesUnderlyingErrorAndDetachedInterval) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->fail_write = true;
    ConcreteAudioRenderWorker audio{pcm_router_config(), first_open_only(gated_router(gate))};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(gate->wait_writes(1));
    audio.invalidate(role, 1);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.failure());
    EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::audio_sink_unavailable);
    const auto frozen = audio.failure_context();
    ASSERT_TRUE(frozen);
    EXPECT_EQ(frozen->origin, AudioFailureOrigin::render_step);
    EXPECT_FALSE(frozen->parent);
    ASSERT_TRUE(frozen->router);
    EXPECT_EQ(frozen->router->reason, aa::audio::RenderFailureReason::sink_write_error);
    EXPECT_EQ(frozen->router->underlying_code, aa::ErrorCode::timeout);
    EXPECT_EQ(frozen->router->output_start, 0U);
    EXPECT_EQ(frozen->router->output_end, 240U);
    EXPECT_FALSE(frozen->router->offending);
    const auto json = audio_failure_json(*frozen);
    EXPECT_NE(json.find("\"underlying_code\":\"timeout\""), std::string::npos);
    ASSERT_FALSE(audio.finish());
    ASSERT_TRUE(audio.failure_context());
    EXPECT_EQ(audio_failure_json(*audio.failure_context()), json);
    EXPECT_EQ(gate->writes, 1U);
}

TEST(WiredReceiver, WorkerSubmitFailureNeverAttachesStaleRouterRenderSnapshot) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        [&](const auto& config) {
        auto opened = gated_router(gate)(config);
        if (opened) {
            EXPECT_TRUE(opened.value().submit({{role, 1, {1'000'000'000}}, pcm}));
            EXPECT_TRUE(opened.value().submit({{role, 2, {1'300'000'000}}, pcm}));
            EXPECT_FALSE(opened.value().render_step());
            EXPECT_TRUE(opened.value().report().render_failure);
        }
        return opened;
    }};
    ASSERT_TRUE(audio.ready());
    ASSERT_TRUE(audio.submit({{role, 3, {-1}}, pcm}, {role, 0, 13, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    const auto frozen = audio.failure_context();
    ASSERT_TRUE(frozen);
    EXPECT_EQ(frozen->origin, AudioFailureOrigin::router_submit);
    EXPECT_FALSE(frozen->router);
    ASSERT_TRUE(frozen->parent);
    EXPECT_EQ(frozen->parent->message_sequence, 3U);
    ASSERT_TRUE(frozen->worker.admission);
    EXPECT_EQ(frozen->worker.admission->parent.delivery.sequence, 13U);
    EXPECT_EQ(frozen->worker.admission->disposition, IdleDisposition::absent);
    EXPECT_FALSE(frozen->worker.last_completion);
    EXPECT_FALSE(frozen->worker.last_success);
    EXPECT_FALSE(frozen->worker.last_idle_close);
    const auto json = audio_failure_json(*frozen);
    ASSERT_FALSE(audio.finish());
    ASSERT_TRUE(audio.failure_context());
    EXPECT_EQ(audio_failure_json(*audio.failure_context()), json);
    EXPECT_EQ(gate->writes, 0U);
    ASSERT_TRUE(audio.final_report()->render_failure);
    EXPECT_EQ(audio.final_report()->render_failure->reason, aa::audio::RenderFailureReason::single_gap);
}

TEST(WiredReceiver, WorkerRenderFailureMatchesFullHeaderAndOmitsAmbiguousDispatch) {
    ReceiverLogScope logging{g_running};
    for (const bool ambiguous : {false, true}) {
        SCOPED_TRACE(ambiguous);
        auto gate = std::make_shared<RenderGate>();
        ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(960, std::byte{1});
        ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 1, 7}));
        ASSERT_TRUE(gate->wait_writes(1));
        ASSERT_TRUE(audio.submit({{role, 2, {ambiguous ? 0LL : 1'005'000'000LL}}, pcm}, {role, 0, 2, 7}));
        ASSERT_TRUE(audio.submit({{role, 2, {0}}, pcm}, {role, 0, 3, 7}));
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        const auto frozen = audio.failure_context();
        ASSERT_TRUE(frozen);
        ASSERT_TRUE(frozen->router);
        EXPECT_EQ(frozen->router->reason, aa::audio::RenderFailureReason::late);
        if (ambiguous) {
            EXPECT_FALSE(frozen->parent);
            EXPECT_FALSE(frozen->worker.admission);
            EXPECT_NE(audio_failure_json(*frozen).find("\"admission\":null"), std::string::npos);
        }
        else {
            ASSERT_TRUE(frozen->parent);
            EXPECT_EQ(frozen->parent->delivery.sequence, 3U);
            EXPECT_EQ(frozen->parent->original_scheduled.count, 0);
            ASSERT_TRUE(frozen->worker.admission);
            EXPECT_EQ(frozen->worker.admission->parent.delivery.sequence, 3U);
            EXPECT_EQ(frozen->worker.admission->parent.original_scheduled.count, 0);
        }
        const auto json = audio_failure_json(*frozen);
        ASSERT_FALSE(audio.finish());
        ASSERT_TRUE(audio.failure_context());
        EXPECT_EQ(audio_failure_json(*audio.failure_context()), json);
        EXPECT_EQ(gate->writes, 1U);
    }
}

TEST(WiredReceiver, ActualMainIdleAudioCompletesAndRenderFailureNeverReconnects) {
    for (const bool fail_write : {false, true}) {
        auto gate = std::make_shared<RenderGate>();
        gate->fail_write = fail_write;
        runtime_send_audio = true;
        runtime_audio_ack_attempts.store(0);
        runtime_polls.store(0);
        // A failed write reopens the sink (#60); here the replacement cannot open.
        runtime_sink_override = [gate, opens = std::make_shared<int>(0)]()
            -> std::unique_ptr<aa::audio::detail::ObservedAudioSink> {
            if ((*opens)++ != 0) { return {}; }
            return std::make_unique<GatedRenderSink>(gate);
        };
        runtime_on_poll = [gate] { gate->release(); };
        const auto result = run_runtime(false, 200, true);
        runtime_sink_override = {};
        runtime_on_poll = {};
        runtime_send_audio = false;
        EXPECT_EQ(result.code, fail_write ? 1 : 0) << result.output;
        EXPECT_EQ(runtime_connects.load(), 1) << result.output;
        if (fail_write) {
            // ACK-after-admission contract: the admission ACK may already be
            // on the wire when the render fails; the typed session failure
            // below is the invariant, not the ACK count.
            EXPECT_LE(runtime_audio_ack_attempts.load(), 1) << result.output;
        } else {
            EXPECT_EQ(runtime_audio_ack_attempts.load(), 1) << result.output;
        }
        EXPECT_GT(runtime_polls.load(), 0);
        EXPECT_EQ(gate->writes, 1U);
        EXPECT_FALSE(gate->timed_out);
        EXPECT_EQ(gate->drains, 1U);
        EXPECT_EQ(gate->destroyed, 1U);
        EXPECT_EQ(result.output.find("\"to_state\":\"reconnecting\""), std::string::npos);
        if (fail_write) {
            EXPECT_NE(result.output.find("audio_sink_unavailable"), std::string::npos);
            EXPECT_EQ(result.output.find("audio_chunks"), std::string::npos);
        }
    }
}

TEST(WiredReceiver, ActualMainAckFailureUsesTransportRecoveryWithoutRetryingAudio) {
    auto gate = std::make_shared<RenderGate>();
    runtime_send_audio = true;
    runtime_ack_send_failure = true;
    runtime_audio_ack_attempts.store(0);
    runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
    // ACK-after-admission contract: the ACK-send failure surfaces right after
    // dispatch and the owner enters transport recovery while the render is
    // still in flight - the render must not depend on the owner's poll loop.
    gate->release();
    const auto result = run_runtime(false, 200, true);
    runtime_sink_override = {};
    runtime_on_poll = {};
    runtime_send_audio = false;
    runtime_ack_send_failure = false;
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_GT(runtime_connects.load(), 1) << result.output;
    EXPECT_EQ(runtime_audio_ack_attempts.load(), 1);
    EXPECT_LE(gate->writes, 4U);
    EXPECT_EQ(gate->drains, 1U);
    EXPECT_FALSE(gate->timed_out);
    EXPECT_NE(result.output.find("\"to_state\":\"reconnecting\""), std::string::npos);
    EXPECT_NE(result.output.find("\"code\":\"transport_io\""), std::string::npos);
}

TEST(WiredReceiver, ActualMainPropagatesFinalDrainFailureAndJoinsEarlyOpenFailure) {
    auto gate = std::make_shared<RenderGate>();
    gate->released = true;
    gate->fail_drain = true;
    runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
    const auto drained = run_runtime(false, 100, true);
    runtime_sink_override = {};
    EXPECT_EQ(drained.code, 1) << drained.output;
    EXPECT_NE(drained.output.find("\"detail\":\"audio_finish\""), std::string::npos);
    EXPECT_EQ(gate->drains, 1U);
    EXPECT_EQ(gate->destroyed, 1U);
    runtime_sink_override = [] { return std::unique_ptr<aa::audio::detail::ObservedAudioSink>{}; };
    const auto opened = run_runtime(false, 100, true);
    runtime_sink_override = {};
    EXPECT_EQ(opened.code, 3) << opened.output;
    EXPECT_EQ(runtime_connects.load(), 0);
    EXPECT_NE(opened.output.find("\"detail\":\"audio_router\""), std::string::npos);
}

TEST(WiredReceiver, ActualMainPollReportsWorkerOversizeOriginWithoutChangingError) {
    runtime_audio_ack_attempts.store(0);
    runtime_send_audio = true;
    runtime_audio_bytes = 38404;
    const auto result = run_runtime(false, 500, true);
    runtime_audio_bytes = 0;
    runtime_send_audio = false;
    EXPECT_EQ(result.code, 1) << result.output;
    EXPECT_EQ(runtime_audio_ack_attempts.load(), 0);
    EXPECT_NE(result.output.find("\"event\":\"err\",\"detail\":\"poll\",\"code\":\"protocol_payload_oversize\""),
              std::string::npos) << result.output;
    EXPECT_EQ(result.output.find("\"queue_rejection\":"), std::string::npos) << result.output;
}

TEST(WiredReceiver, ActualMainTransientStallIndependentCadenceAndWorstCaseBurst) {
    // Default (lossless, #228): the phone's credit is never withheld by these
    // stalls. --audio-playout-ms 0 keeps the arrival model's stop-and-wait
    // accounting (no burst case: without catch-up it fails late by design).
    for (const bool lossless : {true, false})
    for (const int stall_ms : {0, 50, 100, 150, 200, 250, 300, -50}) {
        if (!lossless && stall_ms < 0) { continue; }
        SCOPED_TRACE(stall_ms);
        SCOPED_TRACE(lossless);
        CadencedPcmSource source;
        source.burst = stall_ms < 0; // Deliberately ACK-paced worst-case, NOT normal PCM cadence.
        // 8 chunks put the last arrival only ~200 ms behind the cursor (step-size
        // dependent); 16 exceeded the cap unambiguously before the #154 catch-up.
        if (source.burst) { source.chunks = 16; }
        auto gate = std::make_shared<RenderGate>();
        gate->first_write_delay = std::chrono::milliseconds{std::abs(stall_ms)};
        runtime_send_audio = true;
        runtime_pcm_source = &source;
        runtime_audio_ack_attempts.store(0);
        runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
        if (!lossless) { runtime_extra_args = {"--audio-playout-ms", "0"}; }
        const auto result = run_runtime(false, 450, true);
        runtime_extra_args.clear();
        runtime_sink_override = {};
        runtime_pcm_source = nullptr;
        runtime_send_audio = false;
        // Arrival model: the third queued chunk of one role arrives before the
        // stalled first write returns, so its credit is withheld instead of
        // over-admitting.
        const bool deferred = !lossless && std::abs(stall_ms) >= 100;
        EXPECT_FALSE(gate->timed_out);
        EXPECT_EQ(runtime_connects.load(), 1);
        EXPECT_EQ(result.output.find("ipc_queue_full"), std::string::npos) << result.output;
        EXPECT_EQ(result.output.find("\"event\":\"audio_credit_deferred\"") != std::string::npos,
                  deferred) << result.output;
        if (source.burst) {
            // #228: default wired playout (60 ms, catch-up off) plays the
            // burst back to back without trimming any audio or ending late.
            EXPECT_EQ(result.code, 0) << result.output;
            EXPECT_EQ(result.output.find("\"event\":\"err\""), std::string::npos) << result.output;
            EXPECT_EQ(result.output.find("{\"event\":\"audio_catch_up\","),
                      std::string::npos) << result.output;
            EXPECT_NE(result.output.find("\"event\":\"wired_media_policy\",\"audio_playout_ms\":60,"
                                         "\"audio_max_unacked\":1,\"video_max_unacked\":1,\"video_hold\":\"match\","
                                         "\"video_delay_ms\":60"),
                      std::string::npos) << result.output;
            EXPECT_NE(result.output.find("\"frames_trimmed\":0,"),
                      std::string::npos) << result.output;
            EXPECT_EQ(source.acks.size(), source.arrivals.size()) << result.output;
            std::cout << "STALL_RESULT mode=worst_case_burst stall_ms=" << std::abs(stall_ms)
                      << " exit=" << result.code << " arrivals=" << source.arrivals.size()
                      << " acks=" << source.acks.size() << '\n' << result.output;
            continue;
        }
        EXPECT_EQ(result.code, 0) << result.output;
        // Ordinary stalls stay inside the credit window: nothing is dropped.
        EXPECT_EQ(result.output.find("audio_stall_bypass"), std::string::npos) << result.output;
        ASSERT_EQ(source.arrivals.size(), 8U) << result.output;
        ASSERT_EQ(source.acks.size(), 8U) << result.output;
        EXPECT_EQ(runtime_audio_ack_attempts.load(), static_cast<int>(source.acks.size()));
        EXPECT_EQ(result.output.find("\"to_state\":\"reconnecting\""), std::string::npos);
        ASSERT_FALSE(gate->completed_ns.empty()) << result.output;
        EXPECT_EQ(gate->drains, 1U);
        EXPECT_EQ(gate->destroyed, 1U);
        EXPECT_EQ(result.output.find("\"event\":\"err\""), std::string::npos) << result.output;
        std::cout << "STALL_RESULT mode=independent_pcm"
                  << " stall_ms=" << std::abs(stall_ms) << " exit=" << result.code
                  << " held_chunks=" << source.held_chunks.size() << '\n';
        for (std::size_t i = 0; i < source.arrivals.size(); ++i) {
            std::cout << "STALL_ARRIVAL chunk=" << i + 1 << " arrival_ns=" << source.arrivals[i];
            if (i < source.acks.size()) { std::cout << " ack_ns=" << source.acks[i]; }
            std::cout << '\n';
        }
        const auto epoch_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            source.epoch.time_since_epoch()).count();
        for (std::size_t i = 0; i < source.arrivals.size(); ++i) {
            EXPECT_GE(source.arrivals[i], static_cast<std::int64_t>(i) * 8192 * 1'000'000'000LL / 192000);
            EXPECT_GE(source.acks[i], source.arrivals[i]);
            if (i + 1 < source.arrivals.size()) { EXPECT_LE(source.acks[i], source.arrivals[i + 1]); }
        }
        EXPECT_EQ(!source.held_chunks.empty(), deferred && stall_ms >= 150); // Chunk 4 is due at 128 ms.
        if (lossless) {
            EXPECT_NE(result.output.find("\"frames_trimmed\":0,"), std::string::npos) << result.output;
        }
        if (deferred) {
            EXPECT_GE(source.acks[2], gate->completed_ns.front() - epoch_ns);
        } else {
            EXPECT_LT(source.acks[2] - source.arrivals[2], 20'000'000);
        }
        for (std::size_t i = 0; i < gate->completed_ns.size(); ++i) {
            std::cout << "STALL_RENDER write=" << i + 1
                      << " entered_ns=" << gate->entered_ns[i] - epoch_ns
                      << " completed_ns=" << gate->completed_ns[i] - epoch_ns << '\n';
        }
        std::cout << result.output;
    }
}

// #60 / HU09: a sink stall far beyond the credit window must not end the
// session. On the arrival model the stalled audio is dropped and ACKed in time,
// then output resumes; the lossless default (#228) queues a 1 s stall whole and
// gives up only a sink that fails.
TEST(WiredReceiver, SinkStallBeyondCreditWindowDropsAudioAndContinues) {
    struct Case {
        const char *name;
        int stall_ms;
        bool fail_write;
        std::optional<int> unacked_ms;
        const char *outcome;
        bool lossless;
    };
    for (const Case c : {Case{"conforming_phone", 1000, false, std::nullopt, "write_returned", false},
                         Case{"hu09_phone", 1000, false, 470, "write_returned", false},
                         Case{"sink_write_timeout", 2500, true, 470, "sink_reopened", false},
                         Case{"lossless_hu09_phone", 1000, false, 470, nullptr, true},
                         Case{"lossless_sink_write_timeout", 2500, true, 470, "sink_reopened", true}}) {
        SCOPED_TRACE(c.name);
        CadencedPcmSource source;
        source.chunks = 80; // ~3.4 s of 8192-byte media chunks at normal cadence
        if (c.unacked_ms) { source.unacked_send_after = std::chrono::milliseconds{*c.unacked_ms}; }
        auto gate = std::make_shared<RenderGate>();
        gate->first_write_delay = std::chrono::milliseconds{c.stall_ms};
        gate->fail_first_write = c.fail_write;
        runtime_send_audio = true;
        runtime_pcm_source = &source;
        runtime_audio_ack_attempts.store(0);
        runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
        if (!c.lossless) { runtime_extra_args = {"--audio-playout-ms", "0"}; }
        const auto result = run_runtime(false, 6000, true);
        runtime_extra_args.clear();
        runtime_sink_override = {};
        runtime_pcm_source = nullptr;
        runtime_send_audio = false;
        EXPECT_EQ(result.code, 0) << result.output;
        EXPECT_EQ(result.output.find("ipc_queue_full"), std::string::npos) << result.output;
        EXPECT_EQ(result.output.find("\"event\":\"err\""), std::string::npos) << result.output;
        if (c.outcome) {
            EXPECT_NE(result.output.find("\"event\":\"audio_stall_bypass\",\"phase\":\"begin\""),
                      std::string::npos) << result.output;
            EXPECT_NE(result.output.find(std::string{"\"outcome\":\""} + c.outcome + "\""),
                      std::string::npos) << result.output;
        } else {
            EXPECT_EQ(result.output.find("audio_stall_bypass"), std::string::npos) << result.output;
            EXPECT_EQ(result.output.find("audio_credit_deferred"), std::string::npos) << result.output;
        }
        if (c.lossless) {
            EXPECT_EQ(result.output.find("audio_playout_overflow"), std::string::npos) << result.output;
            EXPECT_NE(result.output.find("\"frames_trimmed\":0,"), std::string::npos) << result.output;
        }
        ASSERT_EQ(source.arrivals.size(), source.chunks) << result.output;
        EXPECT_EQ(source.acks.size(), source.arrivals.size());
        // Every withheld ACK was released before the phone stopped waiting.
        EXPECT_EQ(source.unacked_sends, 0U);
        std::lock_guard lock(gate->mutex);
        EXPECT_GT(gate->completed_ns.size(), 5U) << "output did not resume after the stall";
        if (c.fail_write) { EXPECT_GE(gate->destroyed, 2U); }
    }
}

// #78 review: a parent already inside the blocked write is not lost when that
// write later succeeds; only parents that never reached the sink are discarded.
TEST(WiredReceiver, StallBypassCountsInFlightRenderedParentAsRendered) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->first_write_delay = std::chrono::milliseconds{3000}; // released explicitly below
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    capture_receiver_stdout();
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    // Given: parent 1 blocks inside the sink write and parents 2-4 queue behind
    // it, the fourth with its credit withheld (four media slots).
    ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(gate->wait_writes(1));
    for (std::uint64_t sequence = 2; sequence <= 4; ++sequence) {
        const auto at = static_cast<std::int64_t>(1'000'000'000 + (sequence - 1) * 5'000'000);
        ASSERT_TRUE(audio.submit({{role, sequence, {at}}, pcm}, {role, 0, sequence, 7}));
    }
    // When: the withheld credit outlives the bypass threshold, then the blocked
    // write returns successfully.
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    (void)audio.take_completion(std::chrono::steady_clock::now());
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_TRUE(audio.finish());
    const auto output = captured_receiver_stdout();
    // Then: the three undispatched parents are discarded and parent 1 rendered.
    EXPECT_NE(output.find("\"phase\":\"begin\",\"trigger\":\"credit_wait\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"discarded\":3,\"in_flight\":1"), std::string::npos) << output;
    EXPECT_NE(output.find("\"outcome\":\"write_returned\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"dropped\":0,\"discarded\":3,\"partial\":0,\"rendered\":1"), std::string::npos)
        << output;
    EXPECT_FALSE(gate->timed_out);
}

// #78 review: a voice parent spans several 50 ms render quanta. If the stall
// blocks its first detached piece, the bypass cancels the rest: the parent is
// partially delivered, its credit settles exactly once and the loss is reported.
TEST(WiredReceiver, StallBypassReportsPartiallyRenderedVoiceParentAsLost) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->first_write_delay = std::chrono::milliseconds{3000}; // released explicitly below
    auto config = pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0});
    config.roles[aa::audio::role_index(aa::audio::Role::guidance)].input_format =
        aa::audio::AudioFormat{16000, 1, 16}; // as the receiver advertises voice audio
    ConcreteAudioRenderWorker audio{config, gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    capture_receiver_stdout();
    const auto role = aa::protocol::ChannelRole::guidance_audio;
    // Given: one 200 ms voice parent (four quanta) whose first piece blocks in the
    // sink; it fills the voice capacity, so its own credit is withheld.
    const std::vector<std::byte> pcm(6400, std::byte{1});
    const aa::channels::AvDeliveryId id{role, 0, 1, 7};
    ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, id));
    ASSERT_TRUE(gate->wait_writes(1));
    // When: the withheld credit outlives the bypass threshold, then the blocked
    // first piece returns successfully.
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    std::vector<aa::channels::AvDeliveryId> settled;
    if (const auto first = audio.take_completion(std::chrono::steady_clock::now())) { settled.push_back(*first); }
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    while (const auto more = audio.take_completion(std::chrono::steady_clock::now() +
                                                   std::chrono::milliseconds{100})) {
        settled.push_back(*more);
    }
    EXPECT_TRUE(audio.finish());
    const auto output = captured_receiver_stdout();
    // Then: the credit settled exactly once, only the first piece was written,
    // and the parent is reported partial (lost remainder), never rendered.
    EXPECT_EQ(settled, (std::vector<aa::channels::AvDeliveryId>{id}));
    EXPECT_EQ(gate->writes, 1U);
    EXPECT_NE(output.find("\"discarded\":0,\"in_flight\":1"), std::string::npos) << output;
    EXPECT_NE(output.find("\"outcome\":\"write_returned\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"dropped\":0,\"discarded\":0,\"partial\":1,\"rendered\":0"), std::string::npos)
        << output;
    EXPECT_FALSE(gate->timed_out);
}

// #78 review: stop() can run while the worker reopens a failed sink without the
// lock; the reopened router must stay private and shut down, never republished.
TEST(WiredReceiver, StopDuringSinkReopenNeverRepublishesRouter) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->first_write_delay = std::chrono::milliseconds{0};
    gate->fail_first_write = true;
    std::mutex mutex;
    std::condition_variable cv;
    bool reopening = false;
    bool proceed = false;
    int opens = 0;
    ConcreteAudioRenderWorker audio{pcm_router_config(), [&](const auto &config) {
        {
            std::unique_lock lock(mutex);
            if (opens++ != 0) {
                reopening = true;
                cv.notify_all();
                cv.wait(lock, [&] { return proceed; });
            }
        }
        return gated_router(gate)(config);
    }};
    ASSERT_TRUE(audio.ready());
    capture_receiver_stdout();
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    // Given: the first write fails and the worker is inside the replacement open().
    ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 1, 7}));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds{2}, [&] { return reopening; }));
    }
    // When: the session stops before that open() returns a healthy router.
    audio.stop();
    {
        std::lock_guard lock(mutex);
        proceed = true;
        cv.notify_all();
    }
    // Then: shutdown is clean, the recovery reports a stop rather than a reopened
    // sink, and both sinks are torn down with nothing written after the stop.
    EXPECT_TRUE(audio.finish());
    const auto output = captured_receiver_stdout();
    EXPECT_EQ(opens, 2);
    EXPECT_NE(output.find("\"outcome\":\"stopped\""), std::string::npos) << output;
    EXPECT_EQ(output.find("\"outcome\":\"sink_reopened\""), std::string::npos) << output;
    std::lock_guard lock(gate->mutex);
    EXPECT_EQ(gate->writes, 1U);
    EXPECT_EQ(gate->destroyed, 2U);
}

// The caller is never held (#520); the ACK is, which stops the phone.
TEST(WiredReceiver, SinkRecoveryQueuesPcmAndHoldsItsAckWhileSelectionLogBlocked) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->first_write_delay = std::chrono::milliseconds{3000}; // released explicitly below
    gate->fail_first_write = true;

    std::mutex log_mutex;
    std::condition_variable log_cv;
    bool reopen_log_entered = false;
    bool allow_reopen_log = false;

    const aa::audio::AudioTelemetryCallbacks callbacks{
        [&](const std::string &line) {
            if (line.find("\"event\":\"audio_sink_selected\"") != std::string::npos &&
                line.find("\"origin\":\"reopen\"") != std::string::npos) {
                std::unique_lock lock(log_mutex);
                reopen_log_entered = true;
                log_cv.notify_all();
                log_cv.wait(lock, [&] { return allow_reopen_log; });
            }
            log_line(line);
        },
        log_media,
    };

    aa::audio::AudioRenderWorker audio{
        aa::audio::pcm_router_config(callbacks, aa::audio::SinkBackend::pulse), callbacks,
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    capture_receiver_stdout();

    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(gate->wait_writes(1));
    // Drain chunk 1's admission ACK so completed_ is empty before sink reopen begins.
    const auto first_ack = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(first_ack.has_value());
    EXPECT_EQ(first_ack->sequence, 1U);

    // Release failing chunk 1 so worker reopens the sink and blocks on sink-selection logging.
    gate->release();
    {
        std::unique_lock lock(log_mutex);
        ASSERT_TRUE(log_cv.wait_for(lock, std::chrono::seconds{5}, [&] { return reopen_log_entered; }));
    }

    std::mutex probe_mutex;
    std::condition_variable probe_cv;
    bool submit_returned = false;
    bool submit_ok = false;
    bool take_returned = false;
    std::optional<aa::channels::AvDeliveryId> second_ack;

    std::thread admit_thread([&] {
        const auto res = audio.submit({{role, 2, {1'100'000'000}}, pcm}, {role, 0, 2, 7});
        std::lock_guard lock(probe_mutex);
        submit_ok = res.has_value();
        submit_returned = true;
        probe_cv.notify_all();
    });
    std::thread ack_thread([&] {
        const auto ack = audio.take_completion(std::chrono::steady_clock::now() +
                                               std::chrono::seconds{2});
        std::lock_guard lock(probe_mutex);
        second_ack = ack;
        take_returned = true;
        probe_cv.notify_all();
    });

    {
        std::unique_lock lock(probe_mutex);
        EXPECT_TRUE(probe_cv.wait_for(lock, std::chrono::seconds{1}, [&] { return submit_returned; }))
            << "submit() waited while wired sink-selection logging was blocked";
        (void)probe_cv.wait_for(lock, std::chrono::milliseconds{60}, [&] { return take_returned; });
        EXPECT_FALSE(take_returned)
            << "ACK/completion proceeded while wired sink-selection logging was blocked";
    }

    {
        std::lock_guard lock(log_mutex);
        allow_reopen_log = true;
        log_cv.notify_all();
    }

    admit_thread.join();
    ack_thread.join();

    EXPECT_TRUE(submit_returned);
    EXPECT_TRUE(submit_ok);
    EXPECT_TRUE(take_returned);
    ASSERT_TRUE(second_ack.has_value());
    EXPECT_EQ(second_ack->sequence, 2U);
    EXPECT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_TRUE(audio.finish());

    const auto output = captured_receiver_stdout();
    EXPECT_NE(output.find("\"event\":\"audio_sink_selected\",\"origin\":\"reopen\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"outcome\":\"sink_reopened\""), std::string::npos) << output;
    std::lock_guard lock(gate->mutex);
    EXPECT_EQ(gate->writes, 2U);
}

class ReceiverPollTransport final : public aa::transport::Transport {
  public:
    wiredtest::ScriptedTransport wire;
    std::thread::id owner = std::this_thread::get_id();
    std::size_t queued = 0;
    std::size_t polls = 0;
    bool wrong_thread = false;
    aa::core::Deadline::Clock::time_point actual_deadline{};
    aa::core::Deadline::Clock::time_point service_deadline{};
    aa::transport::Kind kind() const noexcept override { return wire.kind(); }
    void set_io_deadline(aa::core::Deadline::Clock::time_point value) noexcept override {
        actual_deadline = value;
    }
    aa::core::Result<void> open(aa::core::CancellationToken token) override {
        wrong_thread |= std::this_thread::get_id() != owner;
        return wire.open(token);
    }
    aa::core::Result<void> send(std::span<const std::byte> frame) override {
        wrong_thread |= std::this_thread::get_id() != owner;
        return wire.send(frame);
    }
    aa::core::Result<std::vector<std::byte>> receive() override {
        wrong_thread |= std::this_thread::get_id() != owner;
        if (queued != 0) { --queued; }
        return wire.receive();
    }
    aa::core::Result<std::optional<std::vector<std::byte>>>
    poll_receive(aa::core::Deadline::Clock::time_point until) override {
        ++polls;
        service_deadline = until;
        if (queued != 0) {
            auto frame = receive();
            if (!frame) { return frame.error(); }
            return std::optional{std::move(frame).value()};
        }
        std::mutex mutex;
        std::condition_variable cv;
        std::unique_lock lock(mutex);
        cv.wait_until(lock, until);
        return std::optional<std::vector<std::byte>>{};
    }
    void push(std::vector<std::byte> frame) {
        ++queued;
        wire.push_inbound(std::move(frame));
    }
    void close() noexcept override { wire.close(); }
};

class ReceiverAudioDispatch : public testing::Test {
  protected:
    ReceiverLogScope logging{g_running};
    aa::session::test::MapTrustStore trust;
    aa::session::test::ManualClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    std::shared_ptr<RenderGate> gate = std::make_shared<RenderGate>();
    // Stop-and-wait capacity (four slots, 38,400 B per role): the accounting
    // these tests pin is the arrival model's and wireless's; lossless playout
    // only scales it (LosslessWorkerQueuesThroughASinkStall...).
    static aa::audio::RouterConfig stop_and_wait_config() {
        auto config = pcm_router_config();
        config.playout.lossless = false;
        return config;
    }
    // Failed writes here model a sink that stays broken (no reopen).
    ConcreteAudioRenderWorker audio{stop_and_wait_config(), first_open_only(gated_router(gate))};
    ReceiverPollTransport transport;
    VideoOutlet video{log_line};
    aa::app::WiredSession session{{trust, clock, diagnostics}};
    wiredtest::FakeHandshakeCipher *cipher = nullptr;
    std::optional<aa::ipc::VideoConsumer> consumer;
    std::int64_t base = steady_ns();
    void SetUp() override {
        clock.set({base});
        const aa::trust::PhoneIdentity phone{"synthetic-audio-dispatch"};
        trust.set(phone, aa::trust::Decision::approved);
        ASSERT_TRUE(audio.ready());
        ASSERT_TRUE(session.configure(service_descriptors(
            aa::input::CapabilityDescriptor::bench_defaults())));
        ASSERT_TRUE(register_av_sinks(session, video, audio));
        session.attach_transport(&transport);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        cipher = owned.get();
        session.attach_cipher(std::move(owned));
        ASSERT_TRUE(session.apply(aa::session::Event::start_discovery));
        ASSERT_TRUE(session.phone_discovered(phone));
        ASSERT_TRUE(session.apply(aa::session::Event::transport_ready));
        transport.push(wiredtest::control_frame(
            aa::protocol::encode(aa::protocol::VersionResponse{1, 6, 0}).value()));
        ASSERT_TRUE(session.poll_transport());
        transport.push(wiredtest::control_frame(
            aa::protocol::encode(aa::protocol::EncapsulatedSsl{{std::byte{1}}}).value()));
        ASSERT_TRUE(session.poll_transport());
        ASSERT_TRUE(session.authenticated());
        ASSERT_TRUE(session.announce_services());
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        video.install(std::move(pair.value().producer));
        consumer.emplace(std::move(pair.value().consumer));
        ASSERT_TRUE(receive(100, aa::protocol::encode(
            aa::protocol::AvSinkSetup{aa::protocol::AvSinkCodec::pcm}).value()));
        ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{-17, 0}).value()));
        ASSERT_TRUE(receive(99, aa::protocol::encode(
            aa::protocol::AvSinkSetup{aa::protocol::AvSinkCodec::h264}).value()));
        ASSERT_TRUE(receive(99, aa::protocol::encode(aa::protocol::AvSinkStart{-7, 0}).value()));
        ASSERT_TRUE(session.apply(aa::session::Event::negotiation_succeeded));
    }
    void TearDown() override {
        gate->release();
        (void)audio.finish();
        EXPECT_FALSE(gate->timed_out);
        EXPECT_FALSE(transport.wrong_thread);
    }
    aa::core::Result<bool> receive(std::uint8_t channel, std::vector<std::byte> payload) {
        auto frames = aa::transport::encode_message(
            {channel, aa::transport::MessageKind::specific, std::move(payload)},
            aa::transport::Encryption::encrypted, cipher);
        if (!frames) { return frames.error(); }
        aa::core::Result<bool> result{false};
        for (auto &frame : frames.value()) {
            transport.push(std::move(frame));
            result = session.poll_transport();
            if (!result) { return result.error(); }
        }
        return result;
    }
    aa::core::Result<bool> start_audio_channel(std::uint8_t channel) {
        if (auto setup = receive(channel, aa::protocol::encode(aa::protocol::AvSinkSetup{}).value());
            !setup) {
            return setup;
        }
        return receive(channel, aa::protocol::encode(aa::protocol::AvSinkStart{7, 0}).value());
    }
    // Services the owner until the render worker is idle. It polls with a
    // bound instead of calling receive_with_audio(): that helper re-reads
    // audio.outstanding() and, once the worker has gone idle in between,
    // takes its blocking receive, which on this scripted transport with
    // nothing queued fails as transport_closed (#202). On a live link that
    // blocking receive is the intended idle path and simply waits for the
    // phone's next frame.
    aa::core::Result<void> wait_owner() {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (audio.outstanding() && std::chrono::steady_clock::now() < until) {
            if (auto serviced = service_audio_completions(session, audio); !serviced) {
                return serviced.error();
            }
            const auto slice = std::min(until, std::chrono::steady_clock::now() +
                                                   std::chrono::milliseconds{5});
            auto polled = session.poll_transport(slice);
            if (!polled) { return polled.error(); }
        }
        // Service once more before judging the deadline, so a worker error
        // latched during the last poll is reported as itself, not as a
        // generic timeout, and a queued credit is still sent.
        if (auto serviced = service_audio_completions(session, audio); !serviced) {
            return serviced.error();
        }
        if (audio.outstanding()) { return aa::Error{aa::ErrorCode::timeout}; }
        return {};
    }
};

TEST_F(ReceiverAudioDispatch, BlockedRenderOwnerAcksAdmissionBeforeRenderWhileVideoAndPingStillDispatch) {
    auto pcm = wiredtest::pcm_unit();
    const auto original = pcm;
    const auto before = transport.wire.sent_count();
    ASSERT_TRUE(receive(100, av_data_message(123456, pcm)));
    pcm.assign(pcm.size(), std::byte{0});
    ASSERT_TRUE(gate->wait_writes(1));
    EXPECT_EQ(transport.wire.sent_count(), before);
    EXPECT_TRUE(audio.outstanding());
    // ACK-after-admission contract: the owner credits the admitted delivery
    // while the render is still blocked (no write completed yet) and the PCM
    // reservation stays charged until the render resolves.
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), before + 1);
    const auto admitted = aa::transport::decode_frame(transport.wire.last_sent());
    ASSERT_TRUE(admitted);
    EXPECT_EQ(admitted.value().header.channel, 100);
    EXPECT_EQ(admitted.value().header.encryption, aa::transport::Encryption::encrypted);
    EXPECT_EQ(cipher->open(admitted.value().payload).value(),
              aa::protocol::encode_av_sink_ack(-17).value());
    EXPECT_TRUE(audio.outstanding());
    ASSERT_TRUE(receive(99, av_data_message(654321, wiredtest::kVideoIdr)));
    ASSERT_TRUE(consumer->receive(Milliseconds{500}));
    EXPECT_EQ(consumer->access_unit().timestamp_ns, static_cast<std::uint64_t>(base));
    ASSERT_TRUE(receive(0, aa::protocol::encode(aa::protocol::PingRequest{42, {}}).value()));
    EXPECT_EQ(session.pings_answered(), 1U);
    EXPECT_EQ(transport.wire.sent_count(), before + 3);
    const auto yielded = receive_with_audio(session, audio);
    ASSERT_TRUE(yielded);
    EXPECT_FALSE(yielded.value());
    EXPECT_LT(transport.service_deadline, transport.actual_deadline);
    EXPECT_FALSE(session.failure());
    EXPECT_EQ(transport.wire.sent_count(), before + 3);
    gate->release();
    ASSERT_TRUE(wait_owner());
    EXPECT_EQ(transport.wire.sent_count(), before + 3);
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), before + 3);
    EXPECT_GT(transport.polls, 0U);
    ASSERT_TRUE(audio.finish());
    std::vector<std::byte> rendered;
    for (const auto &chunk : gate->pcm) { rendered.insert(rendered.end(), chunk.begin(), chunk.end()); }
    EXPECT_EQ(rendered, original);
    EXPECT_EQ(gate->timestamps.front().count, base + aa::audio::kWiredPlayoutDepth.count);
    EXPECT_EQ(gate->drains, 1U);
    EXPECT_EQ(gate->destroyed, 1U);
    for (const auto thread : gate->threads) {
        EXPECT_NE(thread, transport.owner);
        EXPECT_EQ(thread, gate->threads.front());
    }
}

TEST_F(ReceiverAudioDispatch, AckSendFailureConsumesPendingWithoutRenderOrAckRetry) {
    ASSERT_TRUE(receive(100, av_data_message(1, wiredtest::pcm_unit())));
    ASSERT_TRUE(gate->wait_writes(1));
    const auto before = transport.wire.sent_count();
    transport.wire.fail_send_at(before);
    gate->release();
    const auto result = wait_owner();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::transport_io);
    EXPECT_FALSE(audio.failure());
    transport.wire.fail_send_at(std::nullopt);
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), before);
    EXPECT_LE(gate->writes, 4U);
    EXPECT_EQ(gate->timestamps.front().count, base + aa::audio::kWiredPlayoutDepth.count);
    EXPECT_FALSE(session.failure());
}

TEST_F(ReceiverAudioDispatch, StopSameIdStartRestartAndReconnectDoNotAckStaleRender) {
    ASSERT_TRUE(receive(100, av_data_message(1, wiredtest::pcm_unit())));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{-17, 0}).value()));
    const auto duplicate = receive(100, av_data_message(2, wiredtest::pcm_unit()));
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().code(), aa::ErrorCode::ipc_queue_full);
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStop{}).value()));
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{-17, 0}).value()));
    clock.set({base + 20'000'000});
    ASSERT_TRUE(receive(100, av_data_message(3, wiredtest::pcm_unit())));
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{-18, 0}).value()));
    session.attach_transport(&transport);
    const auto before = transport.wire.sent_count();
    EXPECT_EQ(gate->drains, 0U);
    gate->release();
    ASSERT_TRUE(wait_owner());
    EXPECT_EQ(transport.wire.sent_count(), before);
    ASSERT_TRUE(audio.finish());
    EXPECT_EQ(gate->writes, 1U);
    EXPECT_EQ(gate->drains, 1U);
}

TEST_F(ReceiverAudioDispatch, StaleRenderFailureStillFailsOwnerWithoutAckOrRecoveryClassification) {
    {
        std::lock_guard lock(gate->mutex);
        gate->fail_write = true;
    }
    ASSERT_TRUE(receive(100, av_data_message(1, wiredtest::pcm_unit())));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStop{}).value()));
    session.attach_transport(&transport);
    const auto before = transport.wire.sent_count();
    gate->release();
    const auto result = wait_owner();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::audio_sink_unavailable);
    ASSERT_TRUE(session.failure());
    EXPECT_EQ(session.failure()->code(), aa::ErrorCode::audio_sink_unavailable);
    EXPECT_EQ(transport.wire.sent_count(), before);
    EXPECT_FALSE(audio.finish());
    EXPECT_FALSE(audio.finish());
    EXPECT_EQ(gate->writes, 1U);
    EXPECT_EQ(gate->drains, 1U);
}

TEST_F(ReceiverAudioDispatch, AdmissionAckThenRenderFailureStillFailsSessionTyped) {
    {
        std::lock_guard lock(gate->mutex);
        gate->fail_write = true;
    }
    ASSERT_TRUE(receive(100, av_data_message(1, wiredtest::pcm_unit())));
    ASSERT_TRUE(gate->wait_writes(1));
    const auto before = transport.wire.sent_count();
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), before + 1);
    const auto acked = aa::transport::decode_frame(transport.wire.last_sent());
    ASSERT_TRUE(acked);
    EXPECT_EQ(acked.value().header.channel, 100);
    EXPECT_EQ(cipher->open(acked.value().payload).value(),
              aa::protocol::encode_av_sink_ack(-17).value());
    gate->release();
    const auto result = wait_owner();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::audio_sink_unavailable);
    ASSERT_TRUE(session.failure());
    EXPECT_EQ(session.failure()->code(), aa::ErrorCode::audio_sink_unavailable);
    EXPECT_EQ(transport.wire.sent_count(), before + 1);
    EXPECT_FALSE(audio.finish());
}

TEST_F(ReceiverAudioDispatch, StopAndRestartKeepsRouterTimelineAndAcksOnlyNewSession) {
    ASSERT_TRUE(receive(100, av_data_message(1, wiredtest::pcm_unit())));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStop{}).value()));
    const auto before = transport.wire.sent_count();
    gate->release();
    ASSERT_TRUE(wait_owner());
    EXPECT_EQ(transport.wire.sent_count(), before);
    EXPECT_EQ(gate->drains, 0U);
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{-18, 0}).value()));
    clock.set({base + 20'000'000});
    ASSERT_TRUE(receive(100, av_data_message(999, wiredtest::pcm_unit())));
    ASSERT_TRUE(wait_owner());
    EXPECT_EQ(transport.wire.sent_count(), before + 1);
    const auto frame = aa::transport::decode_frame(transport.wire.last_sent());
    ASSERT_TRUE(frame);
    EXPECT_EQ(cipher->open(frame.value().payload).value(), aa::protocol::encode_av_sink_ack(-18).value());
    ASSERT_TRUE(audio.finish());
    const auto expected_new_start = base + 20'000'000 + aa::audio::kWiredPlayoutDepth.count;
    const auto new_start = std::find_if(gate->timestamps.begin(), gate->timestamps.end(), [&](const auto &stamp) {
        return stamp.count == expected_new_start;
    });
    EXPECT_NE(new_start, gate->timestamps.end());
    EXPECT_EQ(gate->timestamps.back().count, expected_new_start);
    EXPECT_EQ(gate->drains, 1U);
}

TEST_F(ReceiverAudioDispatch, ConformingRestartFirstChunkIsAdmittedBehindHeldGuidance) {
    const std::vector<std::byte> guidance(2048, std::byte{1});
    ASSERT_TRUE(start_audio_channel(101));
    // A conforming phone sends guidance only while credited (first message per
    // start is uncredited), with output held so every admitted job stays queued.
    std::size_t admitted = 0;
    for (; admitted < 8; ++admitted) {
        const auto acks = transport.wire.sent_count();
        ASSERT_TRUE(receive(101, av_data_message(admitted + 1, guidance)));
        if (admitted == 0) { ASSERT_TRUE(gate->wait_writes(1)); }
        ASSERT_TRUE(service_audio_completions(session, audio));
        if (transport.wire.sent_count() == acks) { ++admitted; break; }
    }
    ASSERT_EQ(admitted, 1U);
    // Live arm B: media restarts while guidance is held; its first chunk is
    // uncredited by protocol, so the receiver must have room for it.
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStop{}).value()));
    ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{-18, 0}).value()));
    const auto media = receive(100, av_data_message(1, std::vector<std::byte>(8192, std::byte{2})));
    ASSERT_TRUE(media) << aa::to_string(media.error().code());
    EXPECT_FALSE(session.failure());
    gate->release();
    ASSERT_TRUE(wait_owner());
}

TEST_F(ReceiverAudioDispatch, EveryGrantedGuidanceCreditFitsWithHeldMedia) {
    const std::vector<std::byte> media(8192, std::byte{2});
    for (std::uint64_t i = 0; i < 2; ++i) {
        ASSERT_TRUE(receive(100, av_data_message(i + 1, media)));
        if (i == 0) { ASSERT_TRUE(gate->wait_writes(1)); }
        ASSERT_TRUE(service_audio_completions(session, audio));
    }
    ASSERT_TRUE(start_audio_channel(101));
    const std::vector<std::byte> guidance(2048, std::byte{1});
    for (std::uint64_t i = 0; i < 8; ++i) {
        const auto acks = transport.wire.sent_count();
        const auto result = receive(101, av_data_message(i + 1, guidance));
        ASSERT_TRUE(result) << aa::to_string(result.error().code());
        ASSERT_TRUE(service_audio_completions(session, audio));
        if (transport.wire.sent_count() == acks) { break; }
    }
    EXPECT_FALSE(session.failure());
    gate->release();
    ASSERT_TRUE(wait_owner());
}

TEST_F(ReceiverAudioDispatch, SmallerMediaCreditReservesMaximumNextEnvelope) {
    const auto before = transport.wire.sent_count();
    ASSERT_TRUE(receive(100, av_data_message(1, std::vector<std::byte>(8192, std::byte{1}))));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(service_audio_completions(session, audio));
    ASSERT_EQ(transport.wire.sent_count(), before + 1);

    ASSERT_TRUE(receive(100, av_data_message(2, std::vector<std::byte>(19200, std::byte{2}))));
    ASSERT_TRUE(service_audio_completions(session, audio));
    // 8192 + 19200 bytes fit, but another full 100 ms envelope would exceed 200 ms.
    EXPECT_EQ(transport.wire.sent_count(), before + 1);
    EXPECT_FALSE(session.failure());
    gate->release();
    ASSERT_TRUE(wait_owner());
    EXPECT_EQ(transport.wire.sent_count(), before + 2);
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), before + 2);
}

TEST_F(ReceiverAudioDispatch, SmallerVoiceWithholdsCreditUntilMaximumEnvelopeFits) {
    ASSERT_TRUE(start_audio_channel(101));
    const auto before = transport.wire.sent_count();
    ASSERT_TRUE(receive(101, av_data_message(1, std::vector<std::byte>(2048, std::byte{1}))));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(service_audio_completions(session, audio));
    // A 6400-byte voice envelope alone consumes the role's entire 200 ms budget.
    EXPECT_EQ(transport.wire.sent_count(), before);
    gate->release();
    ASSERT_TRUE(wait_owner());
    ASSERT_EQ(transport.wire.sent_count(), before + 1);
    clock.set({base + 64'000'000});
    ASSERT_TRUE(receive(101, av_data_message(2, std::vector<std::byte>(6400, std::byte{2}))));
    ASSERT_TRUE(wait_owner());
    EXPECT_EQ(transport.wire.sent_count(), before + 2);
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), before + 2);
    EXPECT_FALSE(session.failure());
}

TEST_F(ReceiverAudioDispatch, AllAdvertisedFirstEnvelopesFitBehindBacklogInDifferentOrders) {
    ASSERT_TRUE(start_audio_channel(101));
    ASSERT_TRUE(start_audio_channel(102));
    const std::array orders{
        std::array<std::uint8_t, 3>{100, 101, 102},
        std::array<std::uint8_t, 3>{101, 102, 100},
        std::array<std::uint8_t, 3>{102, 100, 101}};
    for (const auto &order : orders) {
        SCOPED_TRACE(static_cast<int>(order.front()));
        for (const auto channel : order) {
            ASSERT_TRUE(receive(channel, aa::protocol::encode(aa::protocol::AvSinkStop{}).value()));
            ASSERT_TRUE(receive(channel, aa::protocol::encode(aa::protocol::AvSinkStart{9, 0}).value()));
        }
        std::size_t first_write;
        {
            std::lock_guard lock(gate->mutex);
            gate->released = false;
            first_write = gate->writes + 1;
        }
        const auto before = transport.wire.sent_count();
        std::size_t parents = 0;
        // Fill only with granted credit; the other two roles have not sent their first message.
        for (; parents < 4;) {
            const auto sent = transport.wire.sent_count();
            const auto bytes = order.front() == 100 ? 8192U : 2048U;
            ASSERT_TRUE(receive(order.front(), av_data_message(parents + 1,
                std::vector<std::byte>(bytes, std::byte{1}))));
            ++parents;
            if (parents == 1) { ASSERT_TRUE(gate->wait_writes(first_write)); }
            ASSERT_TRUE(service_audio_completions(session, audio));
            if (transport.wire.sent_count() == sent) { break; }
        }
        ASSERT_LT(parents, 4U) << "credit must stop before a fifth parent can arrive";
        for (std::size_t i = 1; i < order.size(); ++i) {
            const auto bytes = order[i] == 100 ? 19200U : 6400U;
            ASSERT_TRUE(receive(order[i], av_data_message(1,
                std::vector<std::byte>(bytes, std::byte{2}))));
            ++parents;
        }
        EXPECT_FALSE(session.failure());
        gate->release();
        ASSERT_TRUE(wait_owner());
        EXPECT_EQ(transport.wire.sent_count(), before + parents);
        ASSERT_TRUE(service_audio_completions(session, audio));
        EXPECT_EQ(transport.wire.sent_count(), before + parents);
        clock.set({clock.now().count + 300'000'000});
    }
}

TEST_F(ReceiverAudioDispatch, RepeatedMaximumMediaRestartDiscardsUnsentRemainderAndStaleAcks) {
    const std::vector<std::byte> stale(19200, std::byte{0x11});
    const std::vector<std::byte> current(19200, std::byte{0x22});
    ASSERT_TRUE(receive(100, av_data_message(1, stale)));
    ASSERT_TRUE(gate->wait_writes(1));
    const auto before = transport.wire.sent_count();
    for (const int session_id : {-18, -19, -20}) {
        ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStop{}).value()));
        ASSERT_TRUE(receive(100, aa::protocol::encode(aa::protocol::AvSinkStart{session_id, 0}).value()));
        ASSERT_TRUE(receive(100, av_data_message(1, session_id == -20 ? current : stale)));
    }
    gate->release();
    ASSERT_TRUE(wait_owner());
    ASSERT_TRUE(service_audio_completions(session, audio));
    ASSERT_EQ(transport.wire.sent_count(), before + 1);
    const auto frame = aa::transport::decode_frame(transport.wire.last_sent());
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame.value().header.channel, 100);
    EXPECT_EQ(cipher->open(frame.value().payload).value(), aa::protocol::encode_av_sink_ack(-20).value());
    ASSERT_TRUE(audio.finish());
    std::vector<std::byte> rendered;
    for (const auto &chunk : gate->pcm) { rendered.insert(rendered.end(), chunk.begin(), chunk.end()); }
    ASSERT_GE(rendered.size(), current.size());
    // The current parent waits behind one detached 50 ms stale step, so the
    // unchanged live-PCM drift policy may head-trim it by at most 5 ms (960 B).
    constexpr std::size_t kMaxDriftTrimBytes = 960;
    std::size_t current_bytes = 0;
    while (current_bytes < rendered.size() && rendered[rendered.size() - 1 - current_bytes] == current.front()) {
        ++current_bytes;
    }
    EXPECT_LE(current_bytes, current.size());
    EXPECT_GE(current_bytes, current.size() - kMaxDriftTrimBytes);
    // At most one already-detached output step may survive; never the whole stale 100 ms parent.
    EXPECT_LT(rendered.size(), stale.size() + current.size());
    EXPECT_FALSE(audio.outstanding());
    EXPECT_FALSE(audio.take_completion());
}

TEST_F(ReceiverAudioDispatch, SupportedEnvelopeOversizeIsProtocolErrorRatherThanQueuePressure) {
    ASSERT_TRUE(start_audio_channel(101));
    ASSERT_TRUE(start_audio_channel(102));
    for (const std::uint8_t channel : {std::uint8_t{100}, std::uint8_t{101}, std::uint8_t{102}}) {
        SCOPED_TRACE(static_cast<int>(channel));
        const auto before = transport.wire.sent_count();
        const auto bytes = channel == 100 ? 19204U : 6402U;
        const auto rejected = receive(channel, av_data_message(1,
            std::vector<std::byte>(bytes, std::byte{1})));
        ASSERT_FALSE(rejected);
        EXPECT_EQ(rejected.error().code(), aa::ErrorCode::protocol_payload_oversize);
        EXPECT_EQ(transport.wire.sent_count(), before);
    }
    EXPECT_FALSE(audio.outstanding());
    EXPECT_FALSE(audio.take_completion());
}

TEST_F(ReceiverAudioDispatch, VariableMediaParentsRenderFifoAndCreditExactlyOnce) {
    const std::array<std::size_t, 4> sizes{8192, 19200, 8192, 19200};
    std::vector<std::byte> expected;
    auto timestamp = base;
    const auto before = transport.wire.sent_count();
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        SCOPED_TRACE(i);
        const std::vector<std::byte> pcm(sizes[i], std::byte{static_cast<unsigned char>(i + 1)});
        expected.insert(expected.end(), pcm.begin(), pcm.end());
        clock.set({timestamp});
        ASSERT_TRUE(receive(100, av_data_message(i + 1, pcm)));
        if (i == 0) { ASSERT_TRUE(gate->wait_writes(1)); }
        ASSERT_TRUE(service_audio_completions(session, audio));
        if (i == 0) { ASSERT_EQ(transport.wire.sent_count(), before + 1); }
        if (i == 1) { gate->release(); }
        if (i >= 1) {
            const auto owned = wait_owner();
            ASSERT_TRUE(owned) << aa::to_string(owned.error().code());
            EXPECT_EQ(transport.wire.sent_count(), before + i + 1);
            ASSERT_TRUE(service_audio_completions(session, audio));
            EXPECT_EQ(transport.wire.sent_count(), before + i + 1);
        }
        timestamp += static_cast<std::int64_t>(sizes[i]) * 1'000'000'000LL / 192000;
    }
    ASSERT_TRUE(audio.finish());
    std::vector<std::byte> actual;
    for (const auto &chunk : gate->pcm) { actual.insert(actual.end(), chunk.begin(), chunk.end()); }
    EXPECT_EQ(actual, expected);
    EXPECT_FALSE(audio.take_completion());
}

TEST_F(ReceiverAudioDispatch, VariableVoiceParentCreditsRemainFifoAndExactlyOnce) {
    using aa::protocol::ChannelRole;
    const std::array roles{ChannelRole::guidance_audio, ChannelRole::system_audio};
    const std::array<std::size_t, 4> sizes{2048, 6400, 2048, 6400};
    gate->release();
    auto timestamp = base;
    for (const auto role : roles) {
        SCOPED_TRACE(static_cast<int>(role));
        audio.invalidate(role, 100);
        std::vector<aa::channels::AvDeliveryId> admitted;
        std::vector<aa::channels::AvDeliveryId> credited;
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            const aa::channels::AvDeliveryId id{role, 100, i + 1, 7};
            const std::vector<std::byte> pcm(sizes[i], std::byte{1});
            ASSERT_TRUE(audio.submit({{role, i + 1, {timestamp}}, pcm}, id));
            admitted.push_back(id);
            const auto credit = audio.take_completion(std::chrono::steady_clock::now() +
                                                       std::chrono::seconds{2});
            ASSERT_TRUE(credit);
            credited.push_back(*credit);
            timestamp += static_cast<std::int64_t>(sizes[i]) * 1'000'000'000LL / 32000;
        }
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_EQ(credited, admitted);
        EXPECT_FALSE(audio.take_completion());
    }
}

TEST_F(ReceiverAudioDispatch, RepeatedInvalidationReclaimsMaximumParentsWithoutDuplicateCredit) {
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(19200, std::byte{1});
    audio.invalidate(role, 100);
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 100, 1, 7}));
    ASSERT_TRUE(gate->wait_writes(1));
    for (std::uint64_t generation = 101; generation <= 104; ++generation) {
        audio.invalidate(role, generation);
        audio.invalidate(role, generation);
        EXPECT_FALSE(audio.take_completion());
        ASSERT_TRUE(audio.submit({{role, generation, {base}}, pcm}, {role, generation, 1, 7}));
    }
    std::vector<aa::channels::AvDeliveryId> credited;
    while (const auto credit = audio.take_completion()) { credited.push_back(*credit); }
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    while (const auto credit = audio.take_completion()) { credited.push_back(*credit); }
    EXPECT_EQ(credited, (std::vector<aa::channels::AvDeliveryId>{{role, 104, 1, 7}}));
    const aa::channels::AvDeliveryId next{role, 104, 2, 7};
    ASSERT_TRUE(audio.submit({{role, 2, {base + 100'000'000}}, pcm}, next));
    const auto credit = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(credit);
    EXPECT_EQ(*credit, next);
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_FALSE(audio.take_completion());
    EXPECT_FALSE(audio.failure());
    EXPECT_FALSE(audio.outstanding());
}

TEST_F(ReceiverAudioDispatch, PollServiceBudgetIsNonterminalButSessionCancellationControls) {
    const auto idle = session.poll_transport(std::chrono::steady_clock::now());
    ASSERT_TRUE(idle);
    EXPECT_FALSE(idle.value());
    EXPECT_FALSE(session.failure());
    EXPECT_FALSE(session.token().stop_requested());
    EXPECT_EQ(transport.actual_deadline, aa::core::Deadline::Clock::time_point::max());
    const auto polls = transport.polls;
    session.request_stop();
    const auto cancelled = session.poll_transport(std::chrono::steady_clock::now() +
                                                  std::chrono::milliseconds{5});
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.error().code(), aa::ErrorCode::cancelled);
    EXPECT_EQ(transport.polls, polls);
    EXPECT_EQ(session.state(), aa::session::State::stopping);
}

TEST_F(ReceiverAudioDispatch, PollJsonDistinguishesAvPendingDataAndConfigAndSurvivesFailure) {
    ASSERT_TRUE(receive(100, av_data_message(1, wiredtest::pcm_unit())));
    ASSERT_TRUE(gate->wait_writes(1));
    const auto before = transport.wire.sent_count();
    for (const bool config : {false, true}) {
        const auto result = receive(100, config
            ? std::vector<std::byte>{std::byte{0}, std::byte{1}}
            : av_data_message(2, wiredtest::pcm_unit()));
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(), aa::ErrorCode::ipc_queue_full);
        const auto json = poll_error_json(result.error().code(), session, audio);
        EXPECT_NE(json.find(config ? "\"reason\":\"codec_config\"" : "\"reason\":\"data\""),
                  std::string::npos) << json;
        EXPECT_NE(json.find("\"source\":\"av_pending\""), std::string::npos) << json;
        EXPECT_NE(json.find("\"items\":1,\"capacity\":1"), std::string::npos) << json;
        EXPECT_EQ(json.find("remaining_permits"), std::string::npos) << json;
        EXPECT_EQ(json.find("reserved_bytes"), std::string::npos) << json;
        EXPECT_EQ(json.find("reject_channel"), std::string::npos);
        EXPECT_EQ(transport.wire.sent_count(), before);
    }
    const auto saved = session.last_queue_rejection();
    ASSERT_TRUE(session.fail(aa::Error{aa::ErrorCode::ipc_queue_full}));
    EXPECT_EQ(session.last_queue_rejection(), saved);
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(session.last_queue_rejection(), saved);
    session.attach_transport(&transport);
    EXPECT_FALSE(session.last_queue_rejection());
}

TEST_F(ReceiverAudioDispatch, PollJsonReportsWorkerSlotCapacityAndClearsOnNextPoll) {
    const std::vector<std::byte> pcm(4, std::byte{1});
    const auto role = aa::protocol::ChannelRole::media_audio;
    audio.invalidate(role, 100);
    for (std::uint64_t i = 1; i <= 4; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base}}, pcm}, {role, 100, i, -17}));
        if (i == 1) { ASSERT_TRUE(gate->wait_writes(1)); }
    }
    const auto before = transport.wire.sent_count();
    // Deliberately bypass the AV credit gate: the fifth parent is unauthorized.
    const auto result = audio.submit({{role, 5, {base}}, pcm}, {role, 100, 5, -17});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::ipc_queue_full);
    const auto json = poll_error_json(result.error().code(), {}, audio.last_queue_rejection(),
                                      audio.current_rejection_snapshot());
    EXPECT_NE(json.find("\"source\":\"audio_worker\",\"reason\":\"slots\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"items\":4,\"capacity\":4,\"bytes\":16,\"byte_capacity\":38400,\"units\":16,\"unit_capacity\":38400"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"requested_bytes\":4,\"requested_units\":4,\"requested_items\":1,\"remaining_permits\":0,\"reserved_bytes\":0,\"reserved_units\":0"),
              std::string::npos) << json;
    const auto frozen = audio.rejection_snapshot();
    ASSERT_TRUE(frozen);
    ASSERT_TRUE(frozen->active);
    EXPECT_FALSE(frozen->active->write);
    EXPECT_EQ(frozen->active->original_scheduled.count, base);
    EXPECT_EQ(frozen->active->delivery.session_id, -17);
    EXPECT_EQ(frozen->active->delivery.sequence, 1U);
    EXPECT_GT(frozen->active->delivery.generation, 0U);
    ASSERT_TRUE(frozen->active->dequeued_at);
    EXPECT_LE(frozen->active->received_at, *frozen->active->dequeued_at);
    EXPECT_LE(*frozen->active->dequeued_at, frozen->rejected_at);
    ASSERT_TRUE(frozen->oldest_queued_receipt);
    EXPECT_GE(*frozen->oldest_queued_receipt, frozen->active->received_at);
    EXPECT_LE(*frozen->oldest_queued_receipt, frozen->rejected.received_at);
    EXPECT_EQ(frozen->occupied_by_role, (std::array<std::size_t, 4>{4, 0, 0, 0}));
    EXPECT_EQ(frozen->pending_completions_by_role, (std::array<std::size_t, 4>{3, 0, 0, 0}));
    EXPECT_NE(json.find("\"audio_rejection\":"), std::string::npos);
    EXPECT_NE(json.find("\"write\":null"), std::string::npos);
    EXPECT_EQ(json.find("\"pcm\""), std::string::npos);
    EXPECT_EQ(json.find("\"payload\""), std::string::npos);
    while (audio.take_completion()) {}
    EXPECT_EQ(transport.wire.sent_count(), before);
    ASSERT_TRUE(receive(0, aa::protocol::encode(aa::protocol::PingRequest{42, {}}).value()));
    EXPECT_FALSE(session.last_queue_rejection());
    EXPECT_EQ(poll_error_json(aa::ErrorCode::ipc_queue_full, session, audio),
              "{\"event\":\"err\",\"detail\":\"poll\",\"code\":\"ipc_queue_full\"}");
    ASSERT_TRUE(session.fail(result.error()));
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.finish());
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    EXPECT_EQ(transport.wire.sent_count(), before + 1); // Only the explicit ping replied.
}

TEST_F(ReceiverAudioDispatch, RetainedForensicSnapshotDoesNotAttachAfterAcceptedWorkerSubmit) {
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(4, std::byte{1});
    audio.invalidate(role, 100);
    for (std::uint64_t i = 1; i <= 4; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base}}, pcm}, {role, 100, i, -17}));
        if (i == 1) { ASSERT_TRUE(gate->wait_writes(1)); }
    }
    ASSERT_FALSE(audio.submit({{role, 5, {base}}, pcm}, {role, 100, 5, -17}));
    const auto frozen = audio.rejection_snapshot();
    ASSERT_TRUE(frozen);
    ASSERT_TRUE(frozen->active);
    const auto sent = transport.wire.sent_count();
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    while (audio.take_completion()) {} // Credits withheld during the hold, granted after render.
    const aa::channels::AvDeliveryId fresh{role, frozen->active->delivery.generation, 99, -17};
    const auto fresh_submitted = audio.submit({{role, 99, {base + 100'000}}, pcm}, fresh);
    ASSERT_TRUE(fresh_submitted) << aa::to_string(fresh_submitted.error().code());
    EXPECT_EQ(audio.take_completion(), fresh);
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_FALSE(audio.last_queue_rejection());
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    const auto unrelated = poll_error_json(aa::ErrorCode::ipc_queue_full, {}, frozen->queue,
                                          audio.current_rejection_snapshot());
    EXPECT_NE(unrelated.find("\"queue_rejection\":"), std::string::npos);
    EXPECT_EQ(unrelated.find("\"audio_rejection\":"), std::string::npos) << unrelated;
    audio.invalidate(role, fresh.generation + 1);
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    auto other_queue = frozen->queue;
    other_queue.source = aa::diagnostics::QueueSource::av_pending;
    const auto other = poll_error_json(aa::ErrorCode::ipc_queue_full, {}, other_queue, frozen);
    EXPECT_EQ(other.find("\"audio_rejection\":"), std::string::npos);
    ASSERT_TRUE(audio.finish());
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    EXPECT_EQ(transport.wire.sent_count(), sent);
}

TEST_F(ReceiverAudioDispatch, TransientStallWithholdsCreditInsteadOfOverflowAndRestoresExactCapacity) {
    const std::vector<std::byte> pcm(8192, std::byte{0});
    const auto deliver = [&](std::uint64_t index) {
        clock.set({base + static_cast<std::int64_t>(index) * 8192 * 1'000'000'000LL / 192000});
        auto frames = aa::transport::encode_message(
            {100, aa::transport::MessageKind::specific, av_data_message(index, pcm)},
            aa::transport::Encryption::encrypted, cipher);
        EXPECT_TRUE(frames);
        if (!frames) { return aa::core::Result<bool>{frames.error()}; }
        EXPECT_EQ(frames.value().size(), 1U);
        transport.push(std::move(frames.value().front()));
        return receive_with_audio(session, audio);
    };
    const auto expect_last_ack = [&] {
        const auto frame = aa::transport::decode_frame(transport.wire.last_sent());
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame.value().header.channel, 100);
        EXPECT_EQ(cipher->open(frame.value().payload).value(), aa::protocol::encode_av_sink_ack(-17).value());
    };
    // Stalled first write: chunks 1-2 are credited at once, chunk 3 is
    // admitted but its credit is withheld, so a conforming peer stops.
    const auto before = transport.wire.sent_count();
    for (std::uint64_t i = 0; i < 3; ++i) {
        ASSERT_TRUE(deliver(i));
        if (i == 0) { ASSERT_TRUE(gate->wait_writes(1)); }
        EXPECT_EQ(transport.wire.sent_count(), before + std::min<std::size_t>(i + 1, 2));
    }
    ASSERT_TRUE(receive(99, av_data_message(1, wiredtest::kVideoIdr)));
    ASSERT_TRUE(consumer->receive(Milliseconds{500}));
    ASSERT_TRUE(receive(0, aa::protocol::encode(aa::protocol::PingRequest{42, {}}).value()));
    EXPECT_EQ(session.pings_answered(), 1U);
    ASSERT_TRUE(service_audio_completions(session, audio));
    const auto held = transport.wire.sent_count();
    EXPECT_TRUE(audio.outstanding());
    EXPECT_FALSE(session.failure());
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), held + 1); // The withheld credit, exactly once.
    expect_last_ack();
    ASSERT_TRUE(service_audio_completions(session, audio));
    EXPECT_EQ(transport.wire.sent_count(), held + 1);
    EXPECT_FALSE(audio.outstanding());
    {
        std::lock_guard lock(gate->mutex);
        gate->released = false;
    }
    // Same stall again from an idle queue: identical credit pattern.
    const auto refilled = transport.wire.sent_count();
    for (std::uint64_t i = 3; i < 6; ++i) {
        ASSERT_TRUE(deliver(i));
        if (i == 3) { ASSERT_TRUE(gate->wait_writes(4)); }
        EXPECT_EQ(transport.wire.sent_count(), refilled + std::min<std::size_t>(i - 2, 2));
    }
    // A peer ignoring the withheld credit is rejected by the one-pending AV
    // contract before reaching the worker, which never exceeds three jobs.
    const auto violated = deliver(6);
    ASSERT_FALSE(violated);
    EXPECT_EQ(violated.error().code(), aa::ErrorCode::ipc_queue_full);
    const auto snapshot = session.last_queue_rejection();
    ASSERT_TRUE(snapshot);
    EXPECT_EQ(snapshot->source, aa::diagnostics::QueueSource::av_pending);
    EXPECT_EQ(snapshot->reason, aa::diagnostics::QueueReason::data);
    EXPECT_FALSE(audio.last_queue_rejection());
    EXPECT_EQ(transport.wire.sent_count(), refilled + 2);
    ASSERT_TRUE(session.fail(violated.error()));
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_FALSE(audio.outstanding());
    EXPECT_FALSE(audio.failure());
    EXPECT_EQ(gate->writes, 4U); // Three completed parents (one 50 ms step each) and one detached step.
    std::cout << "STALL_ACCOUNTING logical_period_ns=42666666 credited_before_hold=2"
                 " withheld_credit_granted_after_release=1 max_jobs=3 overflow=0"
                 " video=1 ping=1 idle_after_terminal_release=1\n";
}

// Decorates, but never substitutes for, the real backend's write/barrier result.
// Observations are read only after actual-main has joined/destroyed its worker.
struct CadencedGstObservation {
    bool opened = false;
    bool armed = false;
    bool entered = false;
    bool drained = false;
    std::int64_t held_at = 0;
    std::int64_t released_at = 0;
    aa::audio::detail::AppsrcQueueLevel held_queue;
    aa::audio::RenderBarrierStats held_render;
    aa::audio::RenderBarrierStats after_render;
    std::vector<std::int64_t> write_at;
    std::vector<std::int64_t> scheduled_at;
    std::vector<std::int64_t> returned_at;
    std::vector<bool> succeeded;
    std::vector<std::optional<std::int64_t>> playback_slot_at;
};

class CadencedRealGstSink final : public aa::audio::detail::ObservedAudioSink {
  public:
    CadencedRealGstSink(std::unique_ptr<aa::audio::detail::ObservedAudioSink> sink,
                       CadencedGstObservation &observation, int hold_ms, // NOLINT(bugprone-easily-swappable-parameters): milliseconds, not the following write count
                       std::size_t hold_after_writes = 0)
        : sink_(std::move(sink)), observation_(observation), hold_ms_(hold_ms),
          hold_after_writes_(hold_after_writes) {
        if (hold_ms_ != 0 && hold_after_writes_ == 0) { arm(); }
    }
    void arm() {
        if (armed_ || hold_ms_ == 0) { return; }
        armed_ = true;
        observation_.armed = aa::audio::detail::block_downstream_for_test(*sink_);
        if (!observation_.armed) { return; }
        release_ = std::thread([this, hold_ms = hold_ms_] {
            observation_.entered = aa::audio::detail::wait_downstream_block_entered_for_test(
                *sink_, Milliseconds{2000});
            if (observation_.entered) {
                observation_.held_at = steady_ns();
                observation_.held_queue = aa::audio::detail::appsrc_queue_level_for_test(*sink_);
                observation_.held_render = sink_->render_stats();
                std::mutex mutex;
                std::condition_variable cv;
                std::unique_lock lock(mutex);
                cv.wait_until(lock, std::chrono::steady_clock::now() +
                                       std::chrono::milliseconds{hold_ms}, [] { return false; });
            }
            observation_.released_at = steady_ns();
            aa::audio::detail::unblock_downstream_for_test(*sink_);
        });
    }
    ~CadencedRealGstSink() override {
        if (release_.joinable()) { release_.join(); }
        aa::audio::detail::unblock_downstream_for_test(*sink_);
        observation_.after_render = sink_->render_stats();
    }
    aa::core::Result<void> write(const aa::audio::MixedChunk &chunk) override {
        if (hold_after_writes_ != 0 && observation_.write_at.size() + 1 == hold_after_writes_) { arm(); }
        observation_.write_at.push_back(steady_ns());
        observation_.scheduled_at.push_back(chunk.timestamp.count);
        auto result = sink_->write(chunk);
        observation_.returned_at.push_back(steady_ns());
        observation_.succeeded.push_back(result.has_value());
        const auto slot = sink_->last_playback_slot();
        observation_.playback_slot_at.push_back(slot ? std::optional{slot->count} : std::nullopt);
        return result;
    }
    aa::core::Result<void> drain(Milliseconds timeout) override {
        auto result = sink_->drain(timeout);
        observation_.drained = result.has_value();
        return result;
    }
    aa::audio::SinkProbeStats probe_stats() const override { return sink_->probe_stats(); }
    aa::audio::RenderBarrierStats render_stats() const override { return sink_->render_stats(); }
    std::optional<aa::core::Nanoseconds> last_playback_slot() const override {
        return sink_->last_playback_slot();
    }
  private:
    std::unique_ptr<aa::audio::detail::ObservedAudioSink> sink_;
    CadencedGstObservation &observation_;
    std::thread release_;
    int hold_ms_ = 0;
    std::size_t hold_after_writes_ = 0;
    bool armed_ = false;
};

TEST(WiredReceiver, ActualMainRealGstIndependentCadenceReversibleHoldControls) {
    for (const bool lossless : {true, false})
    for (const int hold_ms : {0, 50, 300}) {
        if (!lossless && hold_ms != 300) { continue; } // the accounting differs only there
        SCOPED_TRACE(hold_ms);
        SCOPED_TRACE(lossless);
        CadencedPcmSource source;
        CadencedGstObservation observed;
        runtime_send_audio = true;
        runtime_pcm_source = &source;
        runtime_audio_ack_attempts.store(0);
        runtime_sink_request_override = [&](const aa::audio::detail::SinkOpenRequest &request) {
            auto outcome = real_runtime_sink(request);
            observed.opened = outcome.sink != nullptr;
            if (outcome.sink) {
                outcome.sink = std::make_unique<CadencedRealGstSink>(
                    std::move(outcome.sink), observed, hold_ms);
            }
            return outcome;
        };
        if (!lossless) { runtime_extra_args = {"--audio-playout-ms", "0"}; }
        const auto result = run_runtime(false, 1200, true);
        runtime_extra_args.clear();
        runtime_sink_request_override = {};
        runtime_pcm_source = nullptr;
        runtime_send_audio = false;
        if (!observed.opened) {
            GTEST_SKIP() << "real host GStreamer route unavailable; hold_ms=" << hold_ms
                         << " actual-main output=" << result.output;
        }
        const auto epoch_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            source.epoch.time_since_epoch()).count();
        std::cout << "MAIN_GST hold_ms=" << hold_ms << " exit=" << result.code
                  << " arrivals=" << source.arrivals.size() << " acks=" << source.acks.size()
                  << " armed=" << observed.armed << " entered=" << observed.entered
                  << " held_at_ns=" << (observed.entered ? observed.held_at - epoch_ns : 0)
                  << " released_at_ns=" << (observed.entered ? observed.released_at - epoch_ns : 0)
                  << " held_bytes=" << observed.held_queue.queued_bytes
                  << " held_buffers=" << observed.held_queue.queued_buffers
                  << " held_marker=" << observed.held_render.chain_return_buffers
                  << " held_handoff=" << observed.held_render.handoff_events
                  << " final_marker=" << observed.after_render.chain_return_buffers
                  << " final_handoff=" << observed.after_render.handoff_events << '\n';
        for (std::size_t i = 0; i < source.arrivals.size(); ++i) {
            const auto due_ns = static_cast<std::int64_t>(i) * 8192 * 1'000'000'000LL / 192000;
            std::cout << "MAIN_GST_ARRIVAL chunk=" << i + 1 << " due_ns=" << due_ns
                      << " arrival_ns=" << source.arrivals[i];
            if (i < source.acks.size()) { std::cout << " ack_ns=" << source.acks[i]; }
            std::cout << '\n';
            EXPECT_GE(source.arrivals[i], due_ns);
            if (i < source.acks.size()) {
                EXPECT_GE(source.acks[i], source.arrivals[i]);
                if (i + 1 < source.arrivals.size()) { EXPECT_LE(source.acks[i], source.arrivals[i + 1]); }
            }
        }
        for (std::size_t i = 0; i < observed.returned_at.size(); ++i) {
            std::cout << "MAIN_GST_WRITE write=" << i + 1
                      << " scheduled_ns=" << observed.scheduled_at[i] - epoch_ns
                      << " entered_ns=" << observed.write_at[i] - epoch_ns
                      << " returned_ns=" << observed.returned_at[i] - epoch_ns
                      << " success=" << observed.succeeded[i] << '\n';
        }
        std::cout << result.output;
        EXPECT_EQ(runtime_audio_ack_attempts.load(), static_cast<int>(source.acks.size()));
        EXPECT_EQ(runtime_connects.load(), 1);
        EXPECT_EQ(result.output.find("\"to_state\":\"reconnecting\""), std::string::npos);
        ASSERT_FALSE(observed.succeeded.empty());
        EXPECT_TRUE(std::all_of(observed.succeeded.begin(), observed.succeeded.end(),
                                [](bool succeeded) { return succeeded; }));
        EXPECT_TRUE(observed.drained);
        if (hold_ms != 0) {
            ASSERT_TRUE(observed.armed);
            ASSERT_TRUE(observed.entered);
            EXPECT_EQ(observed.held_render.chain_return_buffers, 0U);
            EXPECT_EQ(observed.held_render.handoff_events, 0U);
            EXPECT_GE(observed.returned_at.front(), observed.released_at);
            EXPECT_GT(observed.after_render.handoff_events, observed.held_render.handoff_events);
        }
        EXPECT_EQ(result.output.find("ipc_queue_full"), std::string::npos);
        ASSERT_EQ(result.code, 0) << result.output;
        ASSERT_EQ(source.arrivals.size(), 8U);
        ASSERT_EQ(source.acks.size(), 8U);
        EXPECT_EQ(result.output.find("ipc_queue_full"), std::string::npos);
        EXPECT_EQ(result.output.find("\"event\":\"err\""), std::string::npos);
        EXPECT_EQ(result.output.find("\"audio_rejection\":"), std::string::npos);
        if (hold_ms == 300 && lossless) {
            // #228: the held write withholds nothing; the phone keeps cadence.
            EXPECT_EQ(result.output.find("\"event\":\"audio_credit_deferred\""), std::string::npos)
                << result.output;
            EXPECT_LT(source.acks[2], observed.released_at - epoch_ns);
            EXPECT_NE(result.output.find("\"frames_trimmed\":0,"), std::string::npos) << result.output;
        } else if (hold_ms == 300) {
            // The held first write keeps the third chunk's credit withheld
            // until the real backend returns; nothing is over-admitted.
            EXPECT_NE(result.output.find("\"event\":\"audio_credit_deferred\""), std::string::npos)
                << result.output;
            EXPECT_GE(source.acks[2], observed.returned_at.front() - epoch_ns);
            EXPECT_GT(source.arrivals[3], observed.released_at - epoch_ns);
        }
    }
}

TEST(WiredReceiver, RealGstReversibleBlockSeparatesPairAdmissionFromMarkerHandoff) {
    ReceiverLogScope logging{g_running};
    namespace detail = aa::audio::detail;
    for (const int scenario : {0, 1, 2, 3}) {
        const bool prefill = scenario % 2 != 0;
        const int hold_ms = scenario < 2 ? 50 : 300;
        detail::ObservedAudioSink *sink = nullptr;
        ConcreteAudioRenderWorker audio{pcm_router_config(), [&](const auto &config) {
            detail::SinkOpenRequest request;
            request.format = config.output_format;
            request.backend = config.backend;
            auto outcome = real_runtime_sink(request);
            sink = outcome.sink.get();
            return detail::open_router_with_sink_for_test(config, std::move(outcome.sink));
        }};
        const auto ready = audio.ready();
        if (!ready || !sink) { GTEST_SKIP() << "real host audio route unavailable"; }
        struct Unblock {
            detail::ObservedAudioSink &sink;
            ~Unblock() { detail::unblock_downstream_for_test(sink); }
        } unblock{*sink};
        ASSERT_TRUE(detail::block_downstream_for_test(*sink));
        if (prefill) {
            (void)detail::prefill_appsrc_for_test(*sink, 4);
            ASSERT_TRUE(detail::wait_downstream_block_entered_for_test(*sink, Milliseconds{2000}));
            ASSERT_GE(detail::prefill_appsrc_for_test(*sink, 65536), 65536U);
        }
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(8192, std::byte{0});
        const auto started = steady_ns();
        ASSERT_TRUE(audio.submit({{role, 1, {started}}, pcm}, {role, 0, 1, 1}));
        ASSERT_TRUE(audio.take_completion());
        ASSERT_TRUE(detail::wait_downstream_block_entered_for_test(*sink, Milliseconds{2000}));
        EXPECT_FALSE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::milliseconds{hold_ms}));
        const auto level = detail::appsrc_queue_level_for_test(*sink);
        const auto probe = sink->probe_stats();
        const auto barrier = sink->render_stats();
        EXPECT_EQ(barrier.handoff_events, 0U);
        EXPECT_EQ(barrier.chain_return_buffers, 0U);
        EXPECT_EQ(probe.buffers, 0U);
        if (prefill) { EXPECT_GE(level.queued_bytes, 65536U); }
        else { EXPECT_LT(level.queued_bytes, 65536U); }
        const auto released = steady_ns();
        detail::unblock_downstream_for_test(*sink);
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_FALSE(audio.failure());
        const auto after = sink->render_stats();
        EXPECT_GE(after.handoff_events, 1U);
        EXPECT_GE(after.chain_return_buffers, 1U);
        std::cout << "STALL_GST phase=" << (prefill ? "pair_admission" : "post_pair_pre_marker")
                  << " hold_ms=" << hold_ms << " held_ns=" << released - started << " queued_bytes=" << level.queued_bytes
                  << " queued_buffers=" << level.queued_buffers << " ingress=" << probe.buffers
                  << " marker=" << barrier.chain_return_buffers << " handoff=" << barrier.handoff_events
                  << " recovered_marker=" << after.chain_return_buffers
                  << " recovered_handoff=" << after.handoff_events << '\n';
    }
}

TEST_F(ReceiverAudioDispatch, PollJsonReportsWorkerByteCapacityBeforeWeightedCapacity) {
    const std::vector<std::byte> pcm(19200, std::byte{1});
    const auto role = aa::protocol::ChannelRole::media_audio;
    audio.invalidate(role, 100);
    ASSERT_TRUE(start_audio_channel(101));
    for (std::uint64_t i = 0; i < 2; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base}}, pcm}, {role, 100, i, 7}));
        if (i == 0) { ASSERT_TRUE(gate->wait_writes(1)); }
    }
    ASSERT_TRUE(receive(101, av_data_message(2, std::vector<std::byte>(1600, std::byte{1}))));
    const auto before = transport.wire.sent_count();
    const auto result = audio.submit({{role, 99, {base}}, std::span{pcm}.first(4)}, {role, 100, 99, 7});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::ipc_queue_full);
    const auto json = poll_error_json(result.error().code(), {}, audio.last_queue_rejection(),
                                      audio.current_rejection_snapshot());
    EXPECT_NE(json.find("\"source\":\"audio_worker\",\"reason\":\"bytes\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"items\":2,\"capacity\":4,\"bytes\":38400,\"byte_capacity\":38400,\"units\":38400,\"unit_capacity\":38400"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"requested_bytes\":4,\"requested_units\":4,\"requested_items\":1,\"remaining_permits\":0,\"reserved_bytes\":0,\"reserved_units\":0"),
              std::string::npos) << json;
    EXPECT_EQ(transport.wire.sent_count(), before);
    const auto frozen = audio.rejection_snapshot();
    ASSERT_TRUE(frozen);
    ASSERT_TRUE(session.fail(result.error()));
    EXPECT_EQ(poll_error_json(result.error().code(), {}, frozen->queue, frozen), json);
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.finish());
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    EXPECT_EQ(poll_error_json(result.error().code(), {}, frozen->queue, frozen), json);
}

TEST(WiredReceiver, PollJsonPreservesSyntheticNonzeroReservationsAndRequiresExactSnapshotCorrelation) {
    const aa::diagnostics::QueueRejection queue{
        aa::diagnostics::QueueSource::audio_worker, aa::diagnostics::QueueReason::bytes,
        aa::protocol::ChannelRole::media_audio, 2, 4, 19204, 38400, 19204, 38400,
        4, 4, 1, 1, 19200, 19200};
    const AudioRejectionSnapshot snapshot{queue, {123},
        {{aa::protocol::ChannelRole::media_audio, 100, 99, 7}, 99, {100}, {110}}};
    const auto json = poll_error_json(aa::ErrorCode::ipc_queue_full, {}, queue, snapshot);
    EXPECT_NE(json.find("\"requested_bytes\":4,\"requested_units\":4,\"requested_items\":1,\"remaining_permits\":1,\"reserved_bytes\":19200,\"reserved_units\":19200}"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"audio_rejection\":"), std::string::npos) << json;
    for (const auto field : {&aa::diagnostics::QueueRejection::remaining_permits,
                             &aa::diagnostics::QueueRejection::reserved_bytes,
                             &aa::diagnostics::QueueRejection::reserved_units,
                             &aa::diagnostics::QueueRejection::requested_items}) {
        auto unrelated = queue;
        ++(unrelated.*field);
        EXPECT_EQ(poll_error_json(aa::ErrorCode::ipc_queue_full, {}, unrelated, snapshot)
                      .find("\"audio_rejection\":"), std::string::npos);
    }
    for (const auto source : {aa::diagnostics::QueueSource::av_pending,
                              aa::diagnostics::QueueSource::audio_router}) {
        auto other = queue;
        other.source = source;
        const auto other_json = poll_error_json(aa::ErrorCode::ipc_queue_full, {}, other, snapshot);
        EXPECT_EQ(other_json.find("remaining_permits"), std::string::npos);
        EXPECT_EQ(other_json.find("reserved_bytes"), std::string::npos);
        EXPECT_EQ(other_json.find("reserved_units"), std::string::npos);
        EXPECT_EQ(other_json.find("requested_items"), std::string::npos);
        EXPECT_EQ(other_json.find("\"audio_rejection\":"), std::string::npos);
    }
}

TEST_F(ReceiverAudioDispatch, PollJsonReportsWorkerSlotPrecedenceWithOtherRolesOccupied) {
    const auto media = aa::protocol::ChannelRole::media_audio;
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const std::vector<std::byte> pcm(9600, std::byte{1});
    audio.invalidate(media, 100);
    for (std::uint64_t i = 1; i <= 4; ++i) {
        ASSERT_TRUE(audio.submit({{media, i, {base + static_cast<std::int64_t>(i - 1) * 50'000'000}}, pcm},
                                 {media, 100, i, 7}));
        if (i == 1) { ASSERT_TRUE(gate->wait_writes(1)); }
    }
    ASSERT_TRUE(start_audio_channel(101));
    ASSERT_TRUE(receive(101, av_data_message(1, std::vector<std::byte>(1600, std::byte{1}))));
    const auto before = transport.wire.sent_count();
    const auto result = audio.submit({{media, 99, {base}}, std::span{pcm}.first(4)},
                                     {media, 100, 99, 7});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::ipc_queue_full);
    const auto frozen = audio.rejection_snapshot();
    ASSERT_TRUE(frozen);
    // All three guards exceed their caps; slots must retain first precedence.
    const auto json = poll_error_json(result.error().code(), {}, frozen->queue, frozen);
    EXPECT_NE(json.find("\"source\":\"audio_worker\",\"reason\":\"slots\",\"role\":1,\"items\":4,\"capacity\":4,\"bytes\":38400,\"byte_capacity\":38400,\"units\":38400,\"unit_capacity\":38400"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"requested_bytes\":4,\"requested_units\":4,\"requested_items\":1,\"remaining_permits\":0,\"reserved_bytes\":0,\"reserved_units\":0"),
              std::string::npos) << json;
    EXPECT_EQ(frozen->occupied_by_role, (std::array<std::size_t, 4>{4, 1, 0, 0}));
    EXPECT_EQ(frozen->pending_completions_by_role, (std::array<std::size_t, 4>{2, 0, 0, 0}));
    std::vector<aa::channels::AvDeliveryId> credits;
    while (const auto id = audio.take_completion()) { credits.push_back(*id); }
    ASSERT_EQ(credits.size(), 2U);
    EXPECT_EQ(transport.wire.sent_count(), before);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    while (const auto id = audio.take_completion()) { credits.push_back(*id); }
    ASSERT_EQ(credits.size(), 5U);
    for (std::uint64_t i = 1; i <= 4; ++i) {
        EXPECT_EQ(std::count(credits.begin(), credits.end(), aa::channels::AvDeliveryId{media, 100, i, 7}), 1);
    }
    EXPECT_EQ(std::count_if(credits.begin(), credits.end(), [guidance](const auto &id) {
        return id.role == guidance;
    }), 1);
    EXPECT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    EXPECT_EQ(audio.rejection_snapshot(), frozen);
    EXPECT_EQ(poll_error_json(result.error().code(), {}, frozen->queue, frozen), json);
    EXPECT_EQ(transport.wire.sent_count(), before);
}

TEST_F(ReceiverAudioDispatch, RemainingPermitReservesNextEnvelopeWithoutChangingAdmissionOrCredit) {
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> half_envelope(9600, std::byte{1});
    audio.invalidate(role, 100);
    for (std::uint64_t i = 1; i <= 4; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base + static_cast<std::int64_t>(i - 1) * 50'000'000}}, half_envelope},
                                 {role, 100, i, 7}));
        if (i == 1) { ASSERT_TRUE(gate->wait_writes(1)); }
    }
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    for (std::uint64_t i = 1; i <= 4; ++i) {
        EXPECT_EQ(audio.take_completion(), (aa::channels::AvDeliveryId{role, 100, i, 7}));
    }
    EXPECT_FALSE(audio.take_completion());
    const auto drained = audio.credit_observation_for_test();
    ASSERT_GT(drained.size, 0U);
    EXPECT_EQ(drained.events[drained.size - 1].worker.roles[0].credits, 2U);
    std::size_t prior_writes;
    {
        std::lock_guard lock(gate->mutex);
        gate->released = false;
        prior_writes = gate->writes;
    }
    const auto before = transport.wire.sent_count();
    const std::vector<std::byte> envelope(19200, std::byte{1});
    const aa::channels::AvDeliveryId id{role, 100, 5, 7};
    // Of two outstanding permits, this arrival consumes one. The other still
    // reserves a full envelope; request + reservation exactly fits 38400.
    ASSERT_TRUE(audio.submit({{role, 5, {base + 200'000'000}}, envelope}, id));
    ASSERT_TRUE(gate->wait_writes(prior_writes + 1));
    const auto held = audio.credit_observation_for_test();
    ASSERT_GT(held.size, 0U);
    const auto state = held.events[held.size - 1].worker.roles[0];
    EXPECT_EQ(state.slots, 1U);
    EXPECT_EQ(state.bytes, 19200U);
    EXPECT_EQ(state.units, 19200U);
    EXPECT_EQ(state.credits, 1U);
    EXPECT_FALSE(audio.last_queue_rejection());
    EXPECT_FALSE(audio.take_completion());
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_EQ(audio.take_completion(), id);
    EXPECT_FALSE(audio.take_completion());
    EXPECT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    EXPECT_EQ(transport.wire.sent_count(), before);
}

TEST_F(ReceiverAudioDispatch, PollJsonReportsWorkerWeightedUnitsAcrossAudioRoles) {
    ASSERT_TRUE(receive(100, av_data_message(1, std::vector<std::byte>(19200, std::byte{1}))));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(service_audio_completions(session, audio));
    for (const std::uint8_t channel : {std::uint8_t{101}, std::uint8_t{102}}) {
        ASSERT_TRUE(receive(channel, aa::protocol::encode(aa::protocol::AvSinkSetup{}).value()));
        ASSERT_TRUE(receive(channel, aa::protocol::encode(aa::protocol::AvSinkStart{7, 0}).value()));
        ASSERT_TRUE(receive(channel, av_data_message(1, std::vector<std::byte>(1600, std::byte{1}))));
        ASSERT_TRUE(service_audio_completions(session, audio));
    }
    ASSERT_TRUE(receive(100, av_data_message(2, std::vector<std::byte>(4, std::byte{1}))));
    const auto role = aa::protocol::ChannelRole::guidance_audio;
    audio.invalidate(role, 100);
    const std::vector<std::byte> malformed(6399, std::byte{1});
    ASSERT_TRUE(audio.submit({{role, 98, {base}}, malformed}, {role, 100, 98, 7}));
    // Unauthorized short frames still round UP in the occupancy ledger.
    const auto result = audio.submit({{role, 99, {base}}, std::span{malformed}.first(1)}, {role, 100, 99, 7});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::ipc_queue_full);
    const auto json = poll_error_json(result.error().code(), {}, audio.last_queue_rejection(),
                                      audio.current_rejection_snapshot());
    EXPECT_NE(json.find("\"source\":\"audio_worker\",\"reason\":\"weighted_units\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"items\":1,\"capacity\":4,\"bytes\":6399,\"byte_capacity\":6400,\"units\":38400,\"unit_capacity\":38400"),
              std::string::npos) << json;
    EXPECT_NE(json.find("\"requested_bytes\":1,\"requested_units\":12,\"requested_items\":1,\"remaining_permits\":0,\"reserved_bytes\":0,\"reserved_units\":0"),
              std::string::npos) << json;
    ASSERT_TRUE(session.fail(result.error()));
    EXPECT_EQ(poll_error_json(result.error().code(), {}, audio.last_queue_rejection(),
                              audio.current_rejection_snapshot()), json);
}

TEST(WiredReceiver, WorkerSettledIdleResumesOriginalTimelineAndReportsPrefixExactlyOnce) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const auto base = steady_ns() - 10'000'000'000LL;
    std::atomic<std::int64_t> now{base + 5'000'000};
    ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), gated_router(gate),
        [&] { return aa::core::Nanoseconds{now.load()}; }};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1}); // 240 frames / 5 ms
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    now.store(base + 1'205'000'000);
    // Repeated empty reconciliation must not restart the settled interval.
    audio.invalidate(aa::protocol::ChannelRole::guidance_audio, 1);
    audio.invalidate(aa::protocol::ChannelRole::guidance_audio, 2);
    now.store(base + 2'405'000'000);
    ASSERT_TRUE(audio.submit({{role, 2, {base + 2'405'000'000}}, pcm}, {role, 0, 2, 7}));
    ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_FALSE(audio.failure());
    // A normal next parent neither extends the observation nor logs another resume.
    ASSERT_TRUE(audio.submit({{role, 3, {base + 2'410'000'000}}, pcm}, {role, 0, 3, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.finish());
    const auto output = capture.release();
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_EQ(report->stats.frames_idle_skipped, 115200U);
    EXPECT_EQ(report->stats.frames_skipped, 0U);
    EXPECT_EQ(report->stats.frames_silence, 0U);
    EXPECT_EQ(report->stats.frames_written, 3U);
    EXPECT_EQ(report->stats.frames_output, 720U);
    EXPECT_EQ(gate->timestamps, (std::vector<aa::core::Nanoseconds>{
        {base}, {base + 2'405'000'000}, {base + 2'410'000'000}}));
    const auto resume = "{\"event\":\"audio_idle_resume\",\"id\":1,\"start_ns\":" +
        std::to_string(base + 5'000'000) + ",\"end_ns\":" + std::to_string(base + 2'405'000'000) +
        ",\"idle_ns\":2400000000,\"reason\":\"all_role_idle\",\"emit_ns\":";
    EXPECT_NE(output.find(resume), std::string::npos) << output;
    EXPECT_NE(output.find("{\"event\":\"audio_idle_skipped\",\"id\":1,\"frames_idle_skipped\":115200,"
                          "\"frames_idle_skipped_total\":115200,\"emit_ns\":"), std::string::npos) << output;
    const auto first_resume = output.find("\"event\":\"audio_idle_resume\"");
    const auto first_skip = output.find("\"event\":\"audio_idle_skipped\"");
    ASSERT_NE(first_resume, std::string::npos);
    ASSERT_NE(first_skip, std::string::npos);
    EXPECT_EQ(output.find("\"event\":\"audio_idle_resume\"", first_resume + 1), std::string::npos);
    EXPECT_EQ(output.find("\"event\":\"audio_idle_skipped\"", first_skip + 1), std::string::npos);
}

struct CompletionBarrier {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<aa::audio::WriteCompletion> observed;
    bool blocked = false;
    bool released = false;
    bool timed_out = false;
    void release() {
        const std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }
    void complete(const aa::audio::WriteCompletion &value) {
        std::unique_lock lock(mutex);
        observed.push_back(value);
        if (observed.size() != 2) { return; }
        blocked = true;
        cv.notify_all();
        if (!cv.wait_for(lock, std::chrono::seconds{2}, [&] { return released; })) {
            timed_out = true;
            released = true;
            cv.notify_all();
        }
    }
    bool wait_blocked() {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds{2}, [&] { return blocked; });
    }
};

enum class CompletionIdleOrder { receipt_before_settle, settle_before_advance, settle_after_advance };

void expect_post_completion_idle_order(CompletionIdleOrder order) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    CompletionBarrier barrier;
    // All scheduled and injected times are historical, including the resumed
    // parent, so real-clock elapsed clipping cannot truncate its scheduled gap.
    const auto base = steady_ns() - 30'000'000'000LL;
    constexpr std::int64_t gap_ns = 18'395'020'834; // Floor alignment: exactly 882961 frames at 48 kHz.
    const auto second_end = base + 10'000'000;
    const auto third_start = second_end + gap_ns;
    std::atomic<std::int64_t> now{base + 5'000'000};
    auto config = pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0});
    config.on_write_completed = [&, normal = config.on_write_completed](const auto &value) {
        normal(value); // Forward the real completion observation BEFORE blocking.
        barrier.complete(value);
    };
    struct IdleObservation {
        std::array<std::size_t, 4> pending;
        bool in_flight;
        bool armed;
        aa::audio::RouterReport report;
    };
    std::vector<IdleObservation> settled;
    ConcreteAudioRenderWorker audio{config, gated_router(gate),
        [&] { return aa::core::Nanoseconds{now.load()}; }};
    // Destroyed before audio: fatal assertions also release the callback before
    // the worker destructor joins. The callback wait has its own bounded escape.
    struct ReleaseOnExit {
        CompletionBarrier &barrier;
        ~ReleaseOnExit() { barrier.release(); }
    } release_on_exit{barrier};
    const auto context = [&] {
        return audio_failure_event_json("test_context", aa::ErrorCode::invalid_argument,
                                        audio.failure_context());
    };
    ASSERT_TRUE(audio.ready()) << context();
    audio.on_idle_observed_for_test = [&](const auto &pending, bool flight, bool idle, const auto &report) {
        settled.push_back({pending, flight, idle, report});
    };
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1}); // 240 frames / 5 ms.
    const auto deadline = [] { return std::chrono::steady_clock::now() + std::chrono::seconds{2}; };
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7})) << context();
    ASSERT_TRUE(audio.wait_idle(deadline())) << context();
    ASSERT_FALSE(audio.failure()) << context();
    ASSERT_EQ(settled.size(), 1U) << context();
    // A successful, fully reconciled warm-up establishes output: not startup.
    ASSERT_TRUE(settled.front().armed) << context();
    ASSERT_FALSE(settled.front().in_flight) << context();
    ASSERT_EQ(settled.front().pending, (std::array<std::size_t, 4>{})) << context();
    ASSERT_EQ(settled.front().report.stats.frames_written, 1U) << context();
    ASSERT_EQ(settled.front().report.stats.frames_output, 240U) << context();
    now.store(second_end);
    if (order == CompletionIdleOrder::settle_after_advance) {
        const std::lock_guard lock(gate->mutex);
        gate->released = false;
    }
    ASSERT_TRUE(audio.submit({{role, 2, {base + 5'000'000}}, pcm}, {role, 0, 2, 7})) << context();
    struct ReleaseSinkOnExit {
        RenderGate &gate;
        ~ReleaseSinkOnExit() { gate.release(); }
    } release_sink_on_exit{*gate};
    if (order == CompletionIdleOrder::settle_after_advance) {
        ASSERT_TRUE(gate->wait_writes(2));
        EXPECT_TRUE(audio.worker_observation_for_test().queue.in_flight);
        now.store(third_start);
        gate->release();
    }
    ASSERT_TRUE(barrier.wait_blocked()) << context();
    if (order == CompletionIdleOrder::receipt_before_settle) {
        // External telemetry cannot hold occupancy or defer the idle commitment.
        const auto state = audio.worker_observation_for_test();
        ASSERT_FALSE(state.queue.in_flight) << "external observer blocked before settlement";
        ASSERT_EQ(state.queue.queued_by_role, (std::array<std::size_t, 4>{}));
        ASSERT_TRUE(state.last_idle);
        ASSERT_TRUE(state.last_idle->eligible);
        ASSERT_TRUE(state.last_idle->idle_since);
        ASSERT_EQ(state.last_idle->idle_since->count, second_end);
    }
    {
        const std::lock_guard lock(barrier.mutex);
        ASSERT_FALSE(barrier.released) << context();
        ASSERT_EQ(barrier.observed.size(), 2U) << context();
        EXPECT_EQ(barrier.observed[1].scheduled.count, base + 5'000'000) << context();
        EXPECT_EQ(barrier.observed[1].scheduled_end.count, second_end) << context();
    }
    // Do not compare historical IdleClock values with real sink completion times.
    const bool authorized = order != CompletionIdleOrder::settle_after_advance;
    if (order == CompletionIdleOrder::settle_before_advance) {
        barrier.release();
        ASSERT_TRUE(audio.wait_idle(deadline())) << context();
        ASSERT_EQ(settled.size(), 2U) << context();
        ASSERT_TRUE(settled.back().armed) << context();
        now.store(third_start);
    } else {
        now.store(third_start);
        if (!authorized) {
            ASSERT_EQ(settled.size(), 2U) << context();
            ASSERT_TRUE(settled.back().armed) << context();
            // Receipt below has exactly the same fake time as late settlement:
            // no positive idle interval can be authorized retroactively.
        }
    }
    ASSERT_TRUE(audio.submit({{role, 3, {third_start}}, pcm}, {role, 0, 3, 7})) << context();
    const auto at_admission = audio.worker_observation_for_test();
    const auto admitted = at_admission.last_idle_close;
    ASSERT_TRUE(admitted) << context();
    EXPECT_EQ(admitted->parent.delivery, (aa::channels::AvDeliveryId{role, 0, 3, 7}));
    EXPECT_EQ(admitted->parent.received_at.count, third_start);
    EXPECT_TRUE(admitted->queue.output_established);
    ASSERT_TRUE(admitted->last_completion);
    EXPECT_EQ(admitted->last_completion->scheduled_end.count, second_end);
    ASSERT_TRUE(admitted->last_success);
    EXPECT_LE(admitted->last_completion->completed, admitted->accepted_at);
    {
        const std::lock_guard lock(barrier.mutex);
        EXPECT_EQ(admitted->last_completion->completed, barrier.observed[1].completed);
    }
    EXPECT_LE(admitted->last_success->returned_at, admitted->last_success->reconciled_at);
    EXPECT_LE(admitted->last_success->reconciled_at, admitted->accepted_at);
    EXPECT_EQ(admitted->last_success->contributors, 1U);
    EXPECT_EQ(admitted->last_success->completed, 1U);
    EXPECT_FALSE(admitted->last_success->pending);
    EXPECT_EQ(admitted->last_success->queue.queued_by_role, (std::array<std::size_t, 4>{}));
    EXPECT_FALSE(admitted->last_success->queue.in_flight);
    EXPECT_TRUE(admitted->last_success->queue.output_established);
    {
        EXPECT_FALSE(admitted->queue.in_flight);
        EXPECT_EQ(admitted->queue.queued_by_role, (std::array<std::size_t, 4>{}));
        EXPECT_EQ(admitted->disposition, authorized ? IdleDisposition::authorized
                                                  : IdleDisposition::receipt_not_after_start);
        ASSERT_TRUE(admitted->idle_since);
        EXPECT_EQ(admitted->idle_since->count, authorized ? second_end : third_start);
        EXPECT_LE(admitted->last_completion->completed, admitted->last_success->returned_at);
    }
    barrier.release();
    ASSERT_TRUE(audio.wait_idle(deadline())) << context();
    const auto before_finish = audio.failure_context();
    const auto before_finish_json = before_finish ? audio_failure_json(*before_finish) : std::string{};
    const auto idle_close_before_finish = worker_admission_json(audio.worker_observation_for_test().last_idle_close);
    const auto finished = audio.finish();
    const auto failure = audio.failure_context();
    EXPECT_EQ(failure.has_value(), before_finish.has_value());
    if (failure) { EXPECT_EQ(audio_failure_json(*failure), before_finish_json); }
    EXPECT_EQ(worker_admission_json(audio.worker_observation_for_test().last_idle_close), idle_close_before_finish);
    const auto report = audio.final_report();
    const auto output = capture.release();
    SCOPED_TRACE(output + "\n" + context());
    ASSERT_TRUE(report);
    EXPECT_FALSE(barrier.timed_out);
    EXPECT_FALSE(gate->timed_out);
    for (const auto &completion : barrier.observed) {
        const auto event = "{\"event\":\"audio_write_completed\",\"scheduled_ns\":" +
            std::to_string(completion.scheduled.count) + ",\"scheduled_end_ns\":" +
            std::to_string(completion.scheduled_end.count) + ",\"completed_ns\":" +
            std::to_string(completion.completed.count) + ",\"presented_ns\":" +
            (completion.presented ? std::to_string(completion.presented->count)
                                  : std::string{"null"}) +
            ",\"playback_slot_absence\":" +
            (completion.presented ? std::string{"null"}
                : "\"" + std::string{aa::audio::to_string(completion.playback_slot_absence)} + "\"") + ",\"emit_ns\":";
        const auto first = output.find(event);
        ASSERT_NE(first, std::string::npos);
        EXPECT_EQ(output.find(event, first + 1), std::string::npos);
    }
    EXPECT_EQ(report->stats.frames_silence, 0U);
    EXPECT_EQ(report->stats.frames_skipped, 0U);
    ASSERT_GE(settled.size(), 2U);
    EXPECT_FALSE(settled[1].in_flight);
    EXPECT_EQ(settled[1].report.stats.frames_written, 2U);
    EXPECT_EQ(settled[1].report.stats.frames_output, 480U);
    {
        EXPECT_TRUE(settled[1].armed);
        EXPECT_EQ(settled[1].pending, (std::array<std::size_t, 4>{}));
    }
    if (authorized) {
        EXPECT_TRUE(finished);
        EXPECT_FALSE(audio.failure());
        EXPECT_FALSE(failure);
        EXPECT_FALSE(report->render_failure);
        EXPECT_EQ(report->stats.frames_idle_skipped, 882961U);
        EXPECT_EQ(report->stats.frames_retained, 720U);
        EXPECT_EQ(report->stats.frames_output, 720U);
        EXPECT_EQ(gate->writes, 3U);
        EXPECT_EQ(barrier.observed.size(), 3U);
        EXPECT_EQ(gate->timestamps.back().count, base + (480LL + 882961LL) * 1'000'000'000 / 48000);
        const auto resume = "{\"event\":\"audio_idle_resume\",\"id\":1,\"start_ns\":" +
            std::to_string(second_end) + ",\"end_ns\":" + std::to_string(third_start) +
            ",\"idle_ns\":18395020834,\"reason\":\"all_role_idle\",\"emit_ns\":";
        EXPECT_NE(output.find(resume), std::string::npos);
        EXPECT_NE(output.find("\"frames_idle_skipped\":882961,\"frames_idle_skipped_total\":882961"),
                  std::string::npos);
        EXPECT_EQ(gate->pcm, (std::vector<std::vector<std::byte>>{pcm, pcm, pcm}));
        for (std::size_t i = 0; i < barrier.observed.size(); ++i) {
            EXPECT_EQ(barrier.observed[i].scheduled, gate->timestamps[i]);
        }
    } else {
        ASSERT_FALSE(finished);
        EXPECT_EQ(finished.error().code(), aa::ErrorCode::invalid_argument);
        ASSERT_TRUE(failure);
        EXPECT_EQ(failure->origin, AudioFailureOrigin::render_step);
        ASSERT_TRUE(failure->parent);
        EXPECT_EQ(failure->parent->delivery, (aa::channels::AvDeliveryId{role, 0, 3, 7}));
        EXPECT_EQ(failure->parent->message_sequence, 3U);
        EXPECT_EQ(failure->parent->original_scheduled.count, third_start);
        EXPECT_EQ(failure->parent->received_at.count, third_start);
        ASSERT_TRUE(failure->worker.admission);
        EXPECT_EQ(worker_admission_json(failure->worker.admission), worker_admission_json(admitted));
        EXPECT_EQ(failure->worker.queue.queued_by_role[0], 1U);
        EXPECT_FALSE(failure->worker.queue.in_flight);
        ASSERT_TRUE(failure->worker.last_completion);
        EXPECT_EQ(failure->worker.last_completion->scheduled_end.count, second_end);
        ASSERT_TRUE(failure->worker.last_success);
        EXPECT_GE(failure->worker.last_success->returned_at, failure->worker.last_completion->completed);
        ASSERT_TRUE(failure->worker.last_idle);
        EXPECT_EQ(failure->worker.last_idle->eligible, order == CompletionIdleOrder::settle_after_advance);
        ASSERT_TRUE(failure->worker.last_idle_close);
        EXPECT_EQ(failure->worker.last_idle_close->parent.delivery.sequence,
                  order == CompletionIdleOrder::receipt_before_settle ? 2U : 3U);
        ASSERT_TRUE(failure->router);
        const auto &snapshot = *failure->router;
        EXPECT_EQ(snapshot.reason, aa::audio::RenderFailureReason::single_gap);
        EXPECT_EQ(snapshot.output_sample_rate, 48000U);
        EXPECT_TRUE(snapshot.base_committed);
        EXPECT_EQ(snapshot.base_ns, base);
        EXPECT_EQ(snapshot.entry_cursor, 480U);
        EXPECT_EQ(snapshot.raw_gap, 882961U);
        EXPECT_EQ(snapshot.uncovered_gap, 882961U);
        EXPECT_EQ(snapshot.cap, 9600U);
        EXPECT_EQ(snapshot.stored_idle.count, 0U);
        EXPECT_EQ(snapshot.stored_backpressure.count, 0U);
        EXPECT_FALSE(snapshot.stored_idle_prefix);
        ASSERT_TRUE(snapshot.effective_idle);
        ASSERT_TRUE(snapshot.effective_backpressure);
        EXPECT_EQ(snapshot.effective_idle->count, 0U);
        EXPECT_EQ(snapshot.effective_idle->excluded_frames, 0U);
        EXPECT_EQ(snapshot.effective_backpressure->count, 0U);
        EXPECT_EQ(snapshot.effective_backpressure->excluded_frames, 0U);
        EXPECT_EQ(report->stats.frames_idle_skipped, 0U);
        EXPECT_EQ(report->stats.frames_output, 480U);
        EXPECT_EQ(gate->writes, 2U);
        EXPECT_EQ(barrier.observed.size(), 2U);
        EXPECT_EQ(output.find("audio_idle_resume"), std::string::npos);
        EXPECT_EQ(output.find("audio_idle_skipped"), std::string::npos);
    }
}

TEST(WiredReceiver, WorkerPostCompletionPreIdleReceiptAuthorizesExactFatalGap) {
    expect_post_completion_idle_order(CompletionIdleOrder::receipt_before_settle);
}

TEST(WiredReceiver, WorkerPostCompletionPreIdleEarlySettlementAuthorizesExactGap) {
    expect_post_completion_idle_order(CompletionIdleOrder::settle_before_advance);
}

TEST(WiredReceiver, WorkerPostCompletionPreIdleLateSettlementCannotAuthorizeExactGap) {
    expect_post_completion_idle_order(CompletionIdleOrder::settle_after_advance);
}

TEST(WiredReceiver, WorkerBlockedCompletionObserverPreservesGenerationStopAndEarlyCapacity) {
    ReceiverLogScope logging{g_running};
    for (const int scenario : {0, 1, 2, 3, 4}) {
        SCOPED_TRACE(scenario);
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        CompletionBarrier barrier;
        const auto base = steady_ns() - 30'000'000'000LL;
        std::atomic<std::int64_t> now{base + 5'000'000};
        auto config = pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0});
        config.on_write_completed = [&](const auto &value) { barrier.complete(value); };
        ConcreteAudioRenderWorker audio{config, gated_router(gate),
            [&] { return aa::core::Nanoseconds{now.load()}; }};
        struct ReleaseOnExit {
            CompletionBarrier &barrier;
            ~ReleaseOnExit() { barrier.release(); }
        } release_on_exit{barrier};
        const auto deadline = [] { return std::chrono::steady_clock::now() + std::chrono::seconds{2}; };
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(960, std::byte{1});
        ASSERT_TRUE(audio.ready());
        ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
        ASSERT_TRUE(audio.wait_idle(deadline()));
        ASSERT_TRUE(audio.take_completion());
        now.store(base + 10'000'000);
        ASSERT_TRUE(audio.submit({{role, 2, {base + 5'000'000}}, pcm}, {role, 0, 2, 7}));
        ASSERT_TRUE(barrier.wait_blocked());
        ASSERT_TRUE(audio.wait_idle(ConcreteAudioRenderWorker::Clock::now()));
        ASSERT_TRUE(audio.take_completion());
        ASSERT_FALSE(audio.take_completion());
        if (scenario == 0) {
            audio.invalidate(role, 1);
            ASSERT_TRUE(audio.submit({{role, 2, {base + 10'000'000}}, pcm}, {role, 1, 2, 7}));
            const auto completion = audio.take_completion();
            ASSERT_TRUE(completion);
            EXPECT_EQ(*completion, (aa::channels::AvDeliveryId{role, 1, 2, 7}));
            EXPECT_FALSE(audio.take_completion());
        } else if (scenario == 1) {
            audio.stop();
            audio.invalidate(role, 1);
            EXPECT_FALSE(audio.worker_observation_for_test().last_idle->eligible);
            EXPECT_FALSE(audio.worker_observation_for_test().last_idle->idle_since);
            EXPECT_FALSE(audio.submit({{role, 2, {base + 10'000'000}}, pcm}, {role, 1, 2, 7}));
            EXPECT_FALSE(audio.take_completion());
        } else {
            now.fetch_add((scenario - 2) * 100'000'000LL);
            const std::vector<std::byte> full(19200, std::byte{1});
            ASSERT_TRUE(audio.submit({{role, 3, {base + 10'000'000}}, full}, {role, 0, 3, 7}));
            const auto admission = audio.worker_observation_for_test().last_idle_close;
            ASSERT_TRUE(admission);
            EXPECT_EQ(admission->disposition, scenario == 2 ? IdleDisposition::receipt_not_after_start
                                                          : IdleDisposition::short_interval);
            const auto first_credit = audio.take_completion();
            ASSERT_TRUE(first_credit);
            EXPECT_EQ(*first_credit, (aa::channels::AvDeliveryId{role, 0, 3, 7}));
            ASSERT_TRUE(audio.submit({{role, 4, {base + 110'000'000}}, full}, {role, 0, 4, 7}));
            EXPECT_FALSE(audio.take_completion());
            const auto rejected = audio.submit({{role, 5, {base + 210'000'000}}, pcm}, {role, 0, 5, 7});
            ASSERT_FALSE(rejected);
            EXPECT_EQ(rejected.error().code(), aa::ErrorCode::ipc_queue_full);
            ASSERT_TRUE(audio.last_queue_rejection());
            EXPECT_EQ(audio.last_queue_rejection()->bytes, 38400U);
            EXPECT_EQ(audio.worker_observation_for_test().queue.queued_by_role[0], 2U);
        }
        barrier.release();
        ASSERT_TRUE(audio.wait_idle(deadline()));
        ASSERT_TRUE(audio.finish());
        EXPECT_FALSE(barrier.timed_out);
        EXPECT_FALSE(gate->timed_out);
        EXPECT_FALSE(audio.failure());
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->stats.frames_idle_skipped, 0U);
        EXPECT_EQ(report->stats.frames_skipped, 0U);
        EXPECT_EQ(report->stats.frames_silence, 0U);
        EXPECT_EQ(barrier.observed.size(), gate->writes);
        if (scenario == 0) {
            EXPECT_EQ(gate->writes, 3U);
            EXPECT_EQ(gate->pcm, (std::vector<std::vector<std::byte>>{pcm, pcm, pcm}));
        } else if (scenario == 1) {
            EXPECT_EQ(gate->writes, 2U);
            EXPECT_FALSE(audio.worker_observation_for_test().last_idle->eligible);
        } else {
            EXPECT_EQ(report->stats.frames_retained, 10080U);
        }
    }
}

TEST(WiredReceiver, WorkerCancelledDuringLeadingSilenceCanRecoverFromSecondIdle) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const auto base = steady_ns() - 10'000'000'000LL;
    // Conservative frame rounding leaves one residual frame before the first
    // authorized range. Its abandoned prefix then fits the 200 ms gap cap.
    std::atomic<std::int64_t> now{base + 5'010'000};
    ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), gated_router(gate),
        [&] { return aa::core::Nanoseconds{now.load()}; }};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    {
        const std::lock_guard lock(gate->mutex);
        gate->released = false;
    }
    now.store(base + 205'010'001);
    ASSERT_TRUE(audio.submit({{role, 2, {base + 205'010'001}}, pcm}, {role, 0, 2, 7}));
    ASSERT_TRUE(gate->wait_writes(2));
    {
        const std::lock_guard lock(gate->mutex);
        ASSERT_EQ(gate->pcm.back(), std::vector<std::byte>(4, std::byte{0}));
        EXPECT_EQ(gate->timestamps.back().count, base + 5'000'000);
    }
    // No resumed PCM has been detached: cancellation leaves authorization live
    // unless healthy worker reconciliation explicitly retires it.
    audio.invalidate(role, 1);
    EXPECT_FALSE(audio.take_completion());
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_FALSE(audio.failure());
    now.store(base + 2'605'010'001);
    ASSERT_TRUE(audio.submit({{role, 3, {base + 2'605'000'000}}, pcm}, {role, 1, 3, 7}));
    const auto completion = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(completion);
    EXPECT_EQ(*completion, (aa::channels::AvDeliveryId{role, 1, 3, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_GT(report->stats.frames_idle_skipped, 115000U);
    EXPECT_EQ(report->stats.frames_skipped, 0U);
    EXPECT_EQ(report->stats.frames_retained, 480U);
    EXPECT_EQ(report->stats.frames_silence, 9601U);
    EXPECT_EQ(gate->timestamps.back().count, base + 2'605'000'000);
    EXPECT_FALSE(gate->timed_out);
    const auto output = capture.release();
    EXPECT_NE(output.find("\"event\":\"audio_idle_resume\",\"id\":2"), std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"audio_idle_skipped\",\"id\":2"), std::string::npos) << output;
}

TEST(WiredReceiver, WorkerIdleSkipCorrelationTotalsSlicesAroundBackpressure) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const auto base = steady_ns() - 10'000'000'000LL;
    std::atomic<std::int64_t> now{base + 5'000'000};
    ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), [&](const auto &config) {
        auto opened = gated_router(gate)(config);
        if (opened) {
            opened.value().note_backpressure({base + 805'000'000}, {base + 1'005'000'000});
        }
        return opened;
    }, [&] { return aa::core::Nanoseconds{now.load()}; }};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    now.store(base + 2'405'000'000);
    ASSERT_TRUE(audio.submit({{role, 2, {base + 2'405'000'000}}, pcm}, {role, 0, 2, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_EQ(report->stats.frames_idle_skipped, 105600U);
    EXPECT_EQ(report->stats.frames_skipped, 9600U);
    EXPECT_EQ(report->stats.frames_silence, 0U);
    EXPECT_EQ(report->stats.frames_written, 2U);
    const auto output = capture.release();
    const auto event = output.find("{\"event\":\"audio_idle_skipped\",\"id\":1,\"frames_idle_skipped\":105600,"
                                   "\"frames_idle_skipped_total\":105600,\"emit_ns\":");
    ASSERT_NE(event, std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"audio_idle_skipped\"", event + 2), std::string::npos) << output;
}

TEST(WiredReceiver, WorkerOtherRolePendingWithoutInflightWriteDoesNotArmIdle) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    const auto base = steady_ns() - 10'000'000'000LL;
    std::atomic<std::int64_t> now{base + 5'000'000};
    ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), gated_router(gate),
        [&] { return aa::core::Nanoseconds{now.load()}; }};
    ASSERT_TRUE(audio.ready());
    bool observed = false;
    bool in_flight = true;
    bool idle_armed = true;
    audio.on_idle_observed_for_test = [&](const auto &pending, bool flight, bool idle, const auto &) {
        if (pending[0] == 0 && pending[1] != 0) {
            observed = true;
            in_flight = flight;
            idle_armed = idle;
        }
    };
    const auto media = aa::protocol::ChannelRole::media_audio;
    const auto voice = aa::protocol::ChannelRole::guidance_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    const std::vector<std::byte> voice_pcm(160, std::byte{1});
    ASSERT_TRUE(audio.submit({{media, 1, {base}}, pcm}, {media, 0, 1, 7}));
    ASSERT_TRUE(gate->wait_writes(1));
    ASSERT_TRUE(audio.submit({{voice, 2, {base + 5'000'000}}, voice_pcm}, {voice, 0, 2, 7}));
    now.fetch_add(2'400'000'000);
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.finish());
    EXPECT_TRUE(observed);
    EXPECT_FALSE(in_flight);
    EXPECT_FALSE(idle_armed);
    EXPECT_EQ(audio.final_report()->stats.frames_idle_skipped, 0U);
}

TEST(WiredReceiver, RealGstSameWorkerIdlePauseResumesWithoutReopeningRoute) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    struct RealRoute {
        RealRoute() { runtime_sink_request_override = real_runtime_sink; }
        ~RealRoute() { runtime_sink_request_override = {}; }
    } real_route;
    std::mutex progress_mutex;
    std::vector<aa::audio::SinkWriteProgress> progress;
    std::vector<aa::audio::WriteCompletion> completions;
    std::vector<aa::audio::RouterReport> settled;
    auto config = pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0});
    config.on_sink_write_progress = [&](const auto &value) {
        const std::lock_guard lock(progress_mutex);
        if (!value.readiness_probe && value.completed_at) { progress.push_back(value); }
    };
    config.on_write_completed = [&, log = config.on_write_completed](const auto &value) {
        log(value);
        const std::lock_guard lock(progress_mutex);
        completions.push_back(value);
    };
    std::size_t opens = 0;
    ConcreteAudioRenderWorker audio{config, [&](const auto &value) {
        ++opens;
        return aa::audio::AudioRouter::open(value);
    }};
    const auto ready = audio.ready();
    if (!ready) {
        (void)audio.finish();
        const auto report = audio.final_report();
        GTEST_SKIP() << "AudioRouter::open real route unavailable: " << aa::to_string(ready.error().code())
                     << " cause=" << (report ? report->sink.cause : "open returned no router")
                     << " output=" << capture.release();
    }
    audio.on_idle_observed_for_test = [&](const auto &pending, bool flight, bool idle, const auto &report) {
        if (!flight && idle && std::all_of(pending.begin(), pending.end(), [](auto count) { return count == 0; })) {
            settled.push_back(report);
        }
    };
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    const auto first = steady_ns();
    ASSERT_TRUE(audio.submit({{role, 1, {first}}, pcm}, {role, 0, 1, 7}));
    const auto first_credit = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(first_credit);
    EXPECT_EQ(*first_credit, (aa::channels::AvDeliveryId{role, 0, 1, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_EQ(settled.size(), 1U);
    const auto before = settled.front();
    std::mutex pause_mutex;
    std::condition_variable pause_cv;
    std::unique_lock pause_lock(pause_mutex);
    const auto pause_start = std::chrono::steady_clock::now();
    pause_cv.wait_until(pause_lock, pause_start + std::chrono::milliseconds{300}, [] { return false; });
    const auto pause_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - pause_start).count();
    // Whole milliseconds are exact 48-frame boundaries on the original timeline.
    const auto second = first + ((steady_ns() - first + 999'999) / 1'000'000) * 1'000'000;
    ASSERT_TRUE(audio.submit({{role, 2, {second}}, pcm}, {role, 0, 2, 7}));
    const auto second_credit = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(second_credit);
    EXPECT_EQ(*second_credit, (aa::channels::AvDeliveryId{role, 0, 2, 7}));
    const auto third = second + 5'000'000;
    ASSERT_TRUE(audio.submit({{role, 3, {third}}, pcm}, {role, 0, 3, 7}));
    const auto third_credit = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(third_credit);
    EXPECT_EQ(*third_credit, (aa::channels::AvDeliveryId{role, 0, 3, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_FALSE(audio.take_completion());
    ASSERT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    const auto output = capture.release();
    EXPECT_EQ(opens, 1U);
    // Contiguous parents may settle together or briefly idle between writes.
    ASSERT_GE(settled.size(), 2U);
    EXPECT_LE(settled.size(), 3U);
    EXPECT_EQ(report->state, aa::audio::RouterState::active);
    EXPECT_EQ(report->sink.selected_element, before.sink.selected_element);
    EXPECT_EQ(report->stats.chunks_submitted, 3U);
    EXPECT_GT(report->stats.frames_idle_skipped, 0U);
    EXPECT_GT(settled.back().render_barrier.chain_return_buffers, before.render_barrier.chain_return_buffers);
    EXPECT_GT(settled.back().render_barrier.handoff_events, before.render_barrier.handoff_events);
    EXPECT_LE(report->stats.frames_silence, 4800U);
    EXPECT_LE(report->stats.frames_output, 5520U);
    EXPECT_EQ(report->stats.frames_retained, 720U);
    EXPECT_EQ(output.find("invalid_argument"), std::string::npos) << output;
    EXPECT_EQ(output.find("reconnect"), std::string::npos) << output;
    for (const auto event : {"\"event\":\"audio_idle_resume\"", "\"event\":\"audio_idle_skipped\"",
                             "\"reason\":\"all_role_idle\""}) {
        const auto position = output.find(event);
        ASSERT_NE(position, std::string::npos) << output;
        EXPECT_EQ(output.find(event, position + 1), std::string::npos) << output;
    }
    EXPECT_NE(output.find("{\"event\":\"audio_idle_resume\",\"id\":1,"), std::string::npos) << output;
    EXPECT_NE(output.find("{\"event\":\"audio_idle_skipped\",\"id\":1,\"frames_idle_skipped\":" +
                          std::to_string(report->stats.frames_idle_skipped) + ",\"frames_idle_skipped_total\":" +
                          std::to_string(report->stats.frames_idle_skipped) + ",\"emit_ns\":"), std::string::npos) << output;
    const std::lock_guard progress_lock(progress_mutex);
    for (const auto scheduled : {first, second, third}) {
        EXPECT_EQ(std::count_if(completions.begin(), completions.end(), [&](const auto &value) {
            return value.scheduled.count == scheduled && value.scheduled_end.count == scheduled + 5'000'000;
        }), 1) << "expected exactly one original scheduled burst " << scheduled;
    }
    ASSERT_FALSE(progress.empty());
    ASSERT_TRUE(progress.front().pts_origin_ns);
    for (const auto &value : progress) {
        EXPECT_EQ(value.pts_origin_ns, progress.front().pts_origin_ns);
        EXPECT_TRUE(value.handoff_at);
        EXPECT_TRUE(value.marker_at);
        EXPECT_FALSE(value.outcome);
    }
    std::cout << "IDLE_RESUME_GST sink=" << report->sink.selected_element << " opens=" << opens
              << " pause_ns=" << pause_ns << " idle_skipped=" << report->stats.frames_idle_skipped
              << " silence_frames=" << report->stats.frames_silence
              << " output_frames=" << report->stats.frames_output
              << " marker=" << before.render_barrier.chain_return_buffers << "->"
              << settled.back().render_barrier.chain_return_buffers
              << " handoff=" << before.render_barrier.handoff_events << "->"
              << settled.back().render_barrier.handoff_events
              << " pts_origin_ns=" << *progress.front().pts_origin_ns << '\n';
}

TEST(WiredReceiver, WorkerShortSettledIdleNeverAuthorizesLongScheduledGap) {
    ReceiverLogScope logging{g_running};
    for (const auto duration : {0LL, 100'000'000LL, 200'000'000LL}) {
        SCOPED_TRACE(duration);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        const auto base = steady_ns() - 10'000'000'000LL;
        std::atomic<std::int64_t> now{base + 5'000'000};
        ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), gated_router(gate),
            [&] { return aa::core::Nanoseconds{now.load()}; }};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(960, std::byte{1});
        ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        now.fetch_add(duration);
        ASSERT_TRUE(audio.submit({{role, 2, {base + 2'405'000'000}}, pcm}, {role, 0, 2, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_TRUE(audio.failure());
        EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::invalid_argument);
        EXPECT_FALSE(audio.finish());
        EXPECT_EQ(audio.final_report()->stats.frames_idle_skipped, 0U);
        const auto output = capture.release();
        EXPECT_EQ(output.find("audio_idle_resume"), std::string::npos) << output;
        EXPECT_EQ(output.find("audio_idle_skipped"), std::string::npos) << output;
    }
}

// Issue 60 v19 7200 FAIL shape: one write held ~500 ms past its scheduled end
// under host load, the phone's next chunk resumed ~500 ms later, and the
// receiver latched single_gap. Time spent blocked inside our own sink write is
// observed, unrenderable time: it is skipped and logged, not fatal.
TEST(WiredReceiver, WorkerSinkStallPastScheduledEndSkipsElapsedGapInsteadOfFailing) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->first_write_delay = std::chrono::milliseconds{600};
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    const auto base = steady_ns();
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_FALSE(audio.failure());
    const auto resumed = steady_ns() + 5'000'000;
    ASSERT_TRUE(audio.submit({{role, 2, {resumed}}, pcm}, {role, 0, 2, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_FALSE(audio.failure());
    ASSERT_TRUE(audio.submit({{role, 3, {resumed + 5'000'000}}, pcm}, {role, 0, 3, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    const bool failed = audio.failure().has_value();
    const bool finished = audio.finish().has_value();
    const auto output = capture.release();
    ASSERT_FALSE(failed) << output;
    ASSERT_TRUE(finished) << output;
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_FALSE(report->render_failure);
    // >=550 ms of the ~600 ms stall is skipped and counted, never synthesized.
    EXPECT_GE(report->stats.frames_skipped, 26'400U);
    EXPECT_LT(report->stats.frames_silence, 9'600U);
    EXPECT_EQ(report->stats.frames_retained, 720U);
    EXPECT_EQ(report->stats.chunks_submitted, 3U);
    EXPECT_GE(report->stats.max_completion_skew.count, 550'000'000);
    const auto continued = std::find_if(gate->timestamps.begin(), gate->timestamps.end(), [&](const auto &stamp) {
        return stamp.count >= resumed + 5'000'000 - 20'834 && stamp.count <= resumed + 5'000'000;
    });
    ASSERT_NE(continued, gate->timestamps.end());
    EXPECT_EQ(gate->pcm[static_cast<std::size_t>(continued - gate->timestamps.begin())], pcm);
    const auto event = output.find("{\"event\":\"audio_sink_stall\",");
    ASSERT_NE(event, std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"audio_sink_stall\"", event + 2), std::string::npos) << output;
}

// #154: after a sink stall the phone delivers its withheld backlog in a burst,
// stamped at about one arrival. The production policy drops the part of that
// burst more than 90 ms behind its arrival, so the next real-time arrival is
// placed normally. Before the catch-up the burst was carried ~600 ms behind
// its arrival and that arrival failed the 200 ms late cap: an
// audio_sink_failure that ended the session (live: 500 ms pipewire-pulse pause).
TEST(WiredReceiver, WorkerStallBurstCatchesUpInsteadOfEndingTheSession) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0},
                          aa::core::Nanoseconds{90'000'000}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(8192, std::byte{1}); // one 42.67 ms phone chunk
    const auto arrival = steady_ns();
    for (std::uint64_t sequence = 1; sequence <= 16; ++sequence) {
        ASSERT_TRUE(audio.submit({{role, sequence, {arrival}}, pcm}, {role, 0, sequence, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_FALSE(audio.failure()) << sequence;
    }
    ASSERT_TRUE(audio.submit({{role, 17, {arrival + 100'000'000}}, pcm}, {role, 0, 17, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    const bool failed = audio.failure().has_value();
    const bool finished = audio.finish().has_value();
    const auto output = capture.release();
    ASSERT_FALSE(failed) << output;
    ASSERT_TRUE(finished) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
    EXPECT_NE(output.find("{\"event\":\"audio_catch_up\",\"frames\":"), std::string::npos) << output;
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_FALSE(report->render_failure);
    // The qualification collector sums each event's own increment at its
    // logged rate (#154 review): together they account every catch-up frame.
    const std::regex catch_up{
        R"(\{"event":"audio_catch_up","frames":([0-9]+),"frames_total":([0-9]+),"rate":48000,"events_lifetime":([0-9]+),"frames_lifetime":([0-9]+)(?:,"emit_ns":[0-9]+)?\})"};
    std::uint64_t logged{};
    std::uint64_t last_total{};
    std::size_t events{};
    for (auto it = std::sregex_iterator(output.begin(), output.end(), catch_up); it != std::sregex_iterator{}; ++it) {
        logged += std::stoull((*it)[1].str());
        last_total = std::stoull((*it)[2].str());
        ++events;
        // The running lifetime totals restore any record the media log drops.
        EXPECT_EQ(std::stoull((*it)[3].str()), events) << output;
        EXPECT_EQ(std::stoull((*it)[4].str()), logged) << output;
    }
    EXPECT_GT(events, 0U) << output;
    EXPECT_EQ(logged, report->stats.frames_caught_up) << output;
    EXPECT_EQ(last_total, report->stats.frames_caught_up) << output;
    // The resumed chunk is written whole, at most 90 ms + one chunk behind its arrival.
    std::lock_guard lock(gate->mutex);
    ASSERT_FALSE(gate->timestamps.empty());
    EXPECT_EQ(gate->pcm.back(), pcm);
    EXPECT_LE(gate->timestamps.back().count, arrival + 100'000'000 + 90'000'000);
}

// Guidance in its production format (16 kHz mono, resampled to the 48 kHz
// output) takes the same catch-up path: a prompt burst after a sink stall is
// trimmed instead of pushing the resumed arrival past the 200 ms late cap.
TEST(WiredReceiver, WorkerGuidanceStallBurstInProductionFormatCatchesUp) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const auto config = pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0},
                                          aa::core::Nanoseconds{90'000'000});
    const auto guidance_format =
        config.roles[aa::audio::role_index(aa::audio::Role::guidance)].input_format;
    ASSERT_EQ(guidance_format, (aa::audio::AudioFormat{16000, 1, 16}));
    const auto arrival = steady_ns() - 10'000'000'000LL;
    std::atomic<std::int64_t> clock_ns{arrival};
    ConcreteAudioRenderWorker audio{config, gated_router(gate),
                                    [&] { return aa::core::Nanoseconds{clock_ns.load()}; }};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::guidance_audio;
    const std::vector<std::byte> pcm(2048, std::byte{1}); // 1024 mono frames: 64 ms at 16 kHz
    for (std::uint64_t sequence = 1; sequence <= 16; ++sequence) {
        ASSERT_TRUE(audio.submit({{role, sequence, {arrival}}, pcm}, {role, 0, sequence, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_FALSE(audio.failure()) << sequence;
    }
    const auto written_end_ns = [&]() -> std::int64_t {
        if (gate->timestamps.empty()) { return arrival; }
        const auto last_piece_frames = static_cast<std::uint64_t>(gate->pcm.back().size() / 4);
        return gate->timestamps.back().count +
            static_cast<std::int64_t>((last_piece_frames * 1'000'000'000ULL) / 48000ULL);
    };
    std::size_t writes_before_resume = 0;
    std::int64_t burst_end_ns = arrival;
    {
        std::lock_guard lock(gate->mutex);
        writes_before_resume = gate->timestamps.size();
        burst_end_ns = written_end_ns();
    }
    clock_ns.store(arrival + 100'000'000);
    ASSERT_TRUE(audio.submit({{role, 17, {arrival + 100'000'000}}, pcm}, {role, 0, 17, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    const bool failed = audio.failure().has_value();
    const bool finished = audio.finish().has_value();
    const auto output = capture.release();
    ASSERT_FALSE(failed) << output;
    ASSERT_TRUE(finished) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_FALSE(report->render_failure);
    EXPECT_EQ(report->stats.chunks_submitted, 17U);
    // Logged at the 48 kHz output rate, never the 16 kHz input rate.
    const std::regex catch_up{
        R"(\{"event":"audio_catch_up","frames":([0-9]+),"frames_total":([0-9]+),"rate":48000,"events_lifetime":([0-9]+),"frames_lifetime":([0-9]+)(?:,"emit_ns":[0-9]+)?\})"};
    std::uint64_t logged{};
    std::size_t events{};
    for (auto it = std::sregex_iterator(output.begin(), output.end(), catch_up); it != std::sregex_iterator{}; ++it) {
        logged += std::stoull((*it)[1].str());
        ++events;
    }
    EXPECT_GT(events, 0U) << output;
    EXPECT_GT(report->stats.frames_caught_up, 0U);
    EXPECT_EQ(logged, report->stats.frames_caught_up) << output;
    std::lock_guard lock(gate->mutex);
    ASSERT_FALSE(gate->timestamps.empty());
    // #181: assert the catch-up cursor invariant on the worker's scheduled
    // 48 kHz timeline (matching IncrementalMaxSizeGuidanceBurstSurvivesTheRealResampler):
    // never more than the 90 ms watermark past the end of the newest parent's
    // own 64 ms PCM. Under CPU load, GStreamer's audioresample/appsink can
    // split a 64 ms chunk down to 96 frames (wholly absorbed by the 5 ms
    // bounded trim) or coalesce a carryover buffer onto chunk 17 while
    // source_phase stays <= 90 ms (causing render_step() to emit three 50 ms
    // quanta so timestamps.back() lands ~29 ms past arrival + 190 ms even
    // though chunk 17 started ~19 ms behind arrival).
    constexpr std::int64_t kGuidanceChunkNs = 64'000'000;
    constexpr std::int64_t kCatchUpWatermarkNs = 90'000'000;
    const auto resumed_arrival = arrival + 100'000'000;
    EXPECT_LE(burst_end_ns, arrival + kGuidanceChunkNs + kCatchUpWatermarkNs);
    if (gate->timestamps.size() > writes_before_resume) {
        EXPECT_LE(gate->timestamps[writes_before_resume].count,
                  resumed_arrival + kCatchUpWatermarkNs);
    }
    EXPECT_LE(written_end_ns(), resumed_arrival + kGuidanceChunkNs + kCatchUpWatermarkNs);
}

// A stand-in for the guidance resampler with a fixed output schedule (#155
// Sol check): call i returns the oldest script(i, buffered) of the 48 kHz
// stereo frames buffered so far (three per 16 kHz sample), at least one. 48
// kHz stereo payloads pass through 1:1.
aa::audio::detail::TestDecodeFn scripted_resampler(
    std::function<std::size_t(std::size_t, std::size_t)> script) {
    struct State {
        std::function<std::size_t(std::size_t, std::size_t)> script;
        std::deque<std::int16_t> buffered;
        std::size_t calls = 0;
    };
    auto state = std::make_shared<State>(State{std::move(script), {}, 0});
    return [state](const aa::audio::EncodedChunk &chunk) -> aa::core::Result<std::vector<std::byte>> {
        if (chunk.input_format.sample_rate_hz == 48000) {
            return std::vector<std::byte>(chunk.payload.begin(), chunk.payload.end());
        }
        for (std::size_t i = 0; i + 1 < chunk.payload.size(); i += 2) {
            std::int16_t sample = 0;
            std::memcpy(&sample, chunk.payload.data() + i, sizeof(sample));
            state->buffered.insert(state->buffered.end(), 3, sample);
        }
        const auto count = std::clamp<std::size_t>(state->script(state->calls++, state->buffered.size()),
                                                   1, state->buffered.size());
        std::vector<std::byte> out(count * 4);
        for (std::size_t f = 0; f < count; ++f) {
            const auto value = state->buffered.front();
            state->buffered.pop_front();
            std::memcpy(out.data() + f * 4, &value, sizeof(value));
            std::memcpy(out.data() + f * 4 + 2, &value, sizeof(value));
        }
        return out;
    };
}

// The production worker admits 6400-byte guidance parents: 200 ms of 16 kHz
// mono. A burst of them stamped 0, 1, 10 and 12 ms apart (Sol re-review and
// check of #155) starts each later parent more than 200 ms behind the cursor
// although its own audio is fresh, and the resampler may split a parent or
// coalesce several into one run. Through the production worker, the burst is
// trimmed rather than ending the session on every output schedule - fixed
// splits and coalescings, Sol's 19098-frame run - and on the real decoder.
TEST(WiredReceiver, WorkerMaxSizeGuidanceBurstSurvivesTheLateCap) {
    ReceiverLogScope logging{g_running};
    using Script = std::function<std::size_t(std::size_t, std::size_t)>;
    const std::vector<std::pair<std::string, Script>> schedules{
        {"real decoder", {}},
        {"one parent per run", [](std::size_t, std::size_t) { return std::size_t{9600}; }},
        {"split then coalesced", [](std::size_t call, std::size_t buffered) {
            return call % 2 == 0 ? std::size_t{96} : buffered; }},
        {"sol 19098-frame run", [](std::size_t call, std::size_t buffered) {
            return call == 0 ? std::size_t{96} : call == 1 ? std::size_t{19098} : buffered; }},
        {"three into one", [](std::size_t call, std::size_t buffered) {
            return call % 3 == 2 ? buffered : std::size_t{96}; }},
    };
    for (const auto &[name, script] : schedules) {
        SCOPED_TRACE(name);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        const Script schedule = script;
        auto open = schedule
            ? ConcreteAudioRenderWorker::OpenRouter{[gate, schedule](const auto &config) {
                  return aa::audio::detail::open_router_with_decoder_for_test(
                      config, std::make_unique<GatedRenderSink>(gate), scripted_resampler(schedule));
              }}
            : gated_router(gate);
        ConcreteAudioRenderWorker audio{
            pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0},
                              aa::core::Nanoseconds{90'000'000}),
            std::move(open)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::guidance_audio;
        const std::vector<std::byte> pcm(6400, std::byte{1}); // the admitted maximum: 200 ms
        const auto arrival = steady_ns();
        std::uint64_t sequence = 1;
        for (const std::int64_t offset_ms : {0, 1, 10, 12, 12, 13, 20, 20}) {
            ASSERT_TRUE(audio.submit({{role, sequence, {arrival + offset_ms * 1'000'000}}, pcm},
                                     {role, 0, sequence, 7})) << sequence;
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_FALSE(audio.failure()) << sequence;
            ++sequence;
        }
        const bool finished = audio.finish().has_value();
        const auto output = capture.release();
        ASSERT_TRUE(finished) << output;
        EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
        EXPECT_NE(output.find("{\"event\":\"audio_catch_up\""), std::string::npos) << output;
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_FALSE(report->render_failure);
        EXPECT_GT(report->stats.frames_caught_up, 0U);
    }
}

// #228: default wired config uses the playout clock (60 ms, catch-up off,
// stop-and-wait max_unacked 1) and emits wired_media_policy + playout_offset_ns.
TEST(WiredReceiver, WiredDefaultPlayoutConfigAndPolicy) {
    const auto cfg = pcm_router_config();
    EXPECT_TRUE(cfg.live_pcm_drift.enabled);
    EXPECT_EQ(cfg.live_pcm_drift.catch_up_watermark, aa::core::Nanoseconds{0});
    EXPECT_TRUE(cfg.playout.enabled);
    EXPECT_TRUE(cfg.playout.lossless);
    EXPECT_EQ(cfg.playout.depth, aa::audio::kWiredPlayoutDepth);
    EXPECT_EQ(cfg.playout.emergency_backlog, aa::core::Nanoseconds{2'000'000'000});
    EXPECT_FALSE(pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}).playout.lossless);

    auto gate = std::make_shared<RenderGate>();
    gate->release();
    CadencedPcmSource source;
    source.chunks = 4;
    runtime_send_audio = true;
    runtime_pcm_source = &source;
    runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
    const auto result = run_runtime(false, 400, true);
    runtime_sink_override = {};
    runtime_pcm_source = nullptr;
    runtime_send_audio = false;

    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_NE(result.output.find("\"event\":\"wired_media_policy\",\"audio_playout_ms\":60,"
                                 "\"audio_max_unacked\":1,\"video_max_unacked\":1,\"video_hold\":\"match\","
                                 "\"video_delay_ms\":60"),
              std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"playout_offset_ns\":"), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"playout_target_ms\":60,"), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"frames_trimmed\":0,"), std::string::npos) << result.output;
    EXPECT_EQ(result.output.find("\"event\":\"audio_catch_up\""), std::string::npos) << result.output;
}

// #330: wired stays stop-and-wait. Read max_unacked from the READY payloads the
// receiver actually sends on the video and audio channels, not only from the
// wired_media_policy line, so the log and the wire cannot drift apart.
TEST(WiredReceiver, WiredReadyPayloadsAdvertiseStopAndWaitOnVideoAndAudio) {
    {
        const std::lock_guard lock(runtime_discovery_mutex);
        runtime_ready_payloads.clear();
    }
    runtime_send_audio = true;
    runtime_send_video = true;
    // Stop as soon as both READYs are on the wire, not on a fixed duration that
    // must also cover startup and authentication; the deadline is only a backstop.
    std::jthread stopper([](const std::stop_token &stop) {
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < give_up) {
            {
                const std::lock_guard lock(runtime_discovery_mutex);
                const auto seen = [](std::uint8_t channel) {
                    return std::any_of(runtime_ready_payloads.begin(), runtime_ready_payloads.end(),
                                       [&](const auto &entry) { return entry.first == channel; });
                };
                if (seen(99) && seen(100)) { break; }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        g_running.store(false);
    });
    const auto result = run_runtime(false, 15000, true);
    stopper.request_stop();
    stopper.join();
    runtime_send_audio = false;
    runtime_send_video = false;
    std::vector<std::pair<std::uint8_t, std::vector<std::byte>>> ready;
    {
        const std::lock_guard lock(runtime_discovery_mutex);
        ready = std::exchange(runtime_ready_payloads, {});
    }

    EXPECT_EQ(result.code, 0) << result.output;
    std::vector<std::pair<std::uint8_t, std::optional<std::uint64_t>>> windows;
    for (const auto &[channel, payload] : ready) {
        windows.emplace_back(channel, wiredtest::ready_max_unacked(payload));
    }
    std::sort(windows.begin(), windows.end());
    const std::vector<std::pair<std::uint8_t, std::optional<std::uint64_t>>> expected{
        {99, std::optional<std::uint64_t>{1}}, {100, std::optional<std::uint64_t>{1}}};
    EXPECT_EQ(windows, expected) << result.output;
    // The policy line names the same window the wire carries.
    EXPECT_NE(result.output.find("\"audio_max_unacked\":1,\"video_max_unacked\":1,"), std::string::npos)
        << result.output;
}

// #228: wired default playout keeps frames_trimmed == 0 for media AND guidance
// in steady state, post-stall bursts, an on-time resampler-split guidance
// parent over media, a 2x200 ms prompt, and a >1 s prompt over media; silence
// is filled only on a real underrun.
TEST(WiredReceiver, WiredPlayoutMediaAndGuidanceBurstsAndPromptsAreLossless) {
    ReceiverLogScope logging{g_running};
    constexpr std::int64_t kMediaChunkNs = 2048LL * 1'000'000'000LL / 48000LL; // 42.67 ms
    constexpr std::int64_t kGuidanceChunkNs = 200'000'000LL;
    const std::vector<std::byte> media_pcm(8192, std::byte{1});
    const std::vector<std::byte> guidance_pcm(6400, std::byte{2}); // 200 ms @ 16 kHz mono

    // 1. Post-stall burst for media (16 chunks at one arrival + resumed chunk).
    {
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto arrival = steady_ns();
        for (std::uint64_t seq = 1; seq <= 16; ++seq) {
            ASSERT_TRUE(audio.submit({{role, seq, {arrival}}, media_pcm}, {role, 0, seq, 7}));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_FALSE(audio.failure()) << seq;
        }
        ASSERT_TRUE(audio.submit({{role, 17, {arrival + 100'000'000}}, media_pcm}, {role, 0, 17, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
        EXPECT_EQ(report->stats.frames_caught_up, 0U) << output;
        EXPECT_EQ(report->stats.frames_silence, 0U) << output;
        EXPECT_EQ(report->stats.playout_underruns, 0U) << output;
    }

    // 2. Post-stall burst for guidance (8 x 200 ms chunks, Sol's 96+19098 split).
    {
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        auto open = ConcreteAudioRenderWorker::OpenRouter{[gate](const auto &config) {
            return aa::audio::detail::open_router_with_decoder_for_test(
                config, std::make_unique<GatedRenderSink>(gate),
                scripted_resampler([](std::size_t call, std::size_t buffered) {
                    return call == 0 ? std::size_t{96} : call == 1 ? std::size_t{19098} : buffered;
                }));
        }};
        ConcreteAudioRenderWorker audio{pcm_router_config(), std::move(open)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::guidance_audio;
        const auto arrival = steady_ns();
        std::uint64_t seq = 1;
        for (const std::int64_t offset_ms : {0, 1, 10, 12, 12, 13, 20, 20}) {
            ASSERT_TRUE(audio.submit({{role, seq, {arrival + offset_ms * 1'000'000}}, guidance_pcm},
                                     {role, 0, seq, 7}));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            ASSERT_FALSE(audio.failure()) << seq;
            ++seq;
        }
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
        EXPECT_EQ(report->stats.frames_caught_up, 0U) << output;
        EXPECT_EQ(report->stats.frames_silence, 0U) << output;
    }

    // 3. On-time 96+19098 resampler-split guidance over concurrent media:
    //    2 x 200 ms prompt AND > 1 s (6 x 200 ms = 1.2 s) prompt.
    for (const std::uint64_t prompt_chunks : {std::uint64_t{2}, std::uint64_t{6}}) {
        SCOPED_TRACE(prompt_chunks);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        auto open = ConcreteAudioRenderWorker::OpenRouter{[gate](const auto &config) {
            return aa::audio::detail::open_router_with_decoder_for_test(
                config, std::make_unique<GatedRenderSink>(gate),
                scripted_resampler([](std::size_t call, std::size_t buffered) {
                    return call == 0 ? std::size_t{96} : call == 1 ? std::size_t{19098} : buffered;
                }));
        }};
        ConcreteAudioRenderWorker audio{pcm_router_config(), std::move(open)};
        ASSERT_TRUE(audio.ready());
        const auto arrival = steady_ns();
        std::uint64_t mseq = 1;
        std::uint64_t gseq = 1;
        const int media_chunks = prompt_chunks == 2 ? 20 : 45;
        for (int k = 0; k < media_chunks; ++k) {
            const std::int64_t t = arrival + k * kMediaChunkNs;
            // In real time, as the phone sends: the worker holds the prompt for
            // each media chunk instead of playing it out alone.
            std::this_thread::sleep_for(std::chrono::nanoseconds{t - steady_ns()});
            ASSERT_TRUE(audio.submit({{aa::protocol::ChannelRole::media_audio, mseq, {t}}, media_pcm},
                                     {aa::protocol::ChannelRole::media_audio, 0, mseq, 7}));
            ++mseq;
            const std::int64_t next_t = t + kMediaChunkNs;
            while (gseq <= prompt_chunks &&
                   arrival + 120'000'000LL + static_cast<std::int64_t>(gseq - 1) * kGuidanceChunkNs < next_t) {
                const std::int64_t gt = arrival + 120'000'000LL +
                    static_cast<std::int64_t>(gseq - 1) * kGuidanceChunkNs;
                ASSERT_TRUE(audio.submit(
                    {{aa::protocol::ChannelRole::guidance_audio, gseq, {gt}}, guidance_pcm},
                    {aa::protocol::ChannelRole::guidance_audio, 0, gseq, 7}));
                ++gseq;
            }
            ASSERT_FALSE(audio.failure()) << k;
        }
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(gseq, prompt_chunks + 1U);
        EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
        EXPECT_EQ(report->stats.frames_caught_up, 0U) << output;
        EXPECT_EQ(report->stats.frames_silence, 0U) << output;
        EXPECT_EQ(report->stats.playout_underruns, 0U) << output;
    }

    // 4. Silence fill happens only on a real underrun (drought > 60 ms depth).
    {
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto arrival = steady_ns();
        ASSERT_TRUE(audio.submit({{role, 1, {arrival}}, media_pcm}, {role, 0, 1, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        // Chunk 2 arrives 30 ms late (inside the 60 ms buffer): no underrun, no silence.
        ASSERT_TRUE(audio.submit({{role, 2, {arrival + kMediaChunkNs + 30'000'000}}, media_pcm},
                                 {role, 0, 2, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        // Chunk 3 arrives 180 ms past its slot (> 60 ms depth): real underrun fills silence.
        ASSERT_TRUE(audio.submit({{role, 3, {arrival + 2 * kMediaChunkNs + 240'000'000}}, media_pcm},
                                 {role, 0, 3, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->stats.playout_underruns, 1U) << output;
        EXPECT_GT(report->stats.frames_silence, 0U) << output;
        EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
        EXPECT_NE(output.find("\"event\":\"audio_playout_underrun\""), std::string::npos) << output;
    }
}

// #228 / #173: CLI validation for --audio-playout-ms, --video-delay-ms, and
// --audio-catch-up-watermark-ms, plus --audio-playout-ms 0 arrival opt-out.
TEST(WiredReceiver, WiredPlayoutCliOptionsAndArrivalModelOptOut) {
    // 1. Arrival-model opt-out (--audio-playout-ms 0) disables playout and video hold.
    {
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        runtime_extra_args = {"--audio-playout-ms", "0"};
        runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
        const auto result = run_runtime(false, 120, true);
        runtime_sink_override = {};
        runtime_extra_args.clear();
        EXPECT_EQ(result.code, 0) << result.output;
        EXPECT_NE(result.output.find("\"event\":\"wired_media_policy\",\"audio_playout_ms\":0,"
                                     "\"audio_max_unacked\":1,\"video_max_unacked\":1,\"video_hold\":\"fixed\","
                                     "\"video_delay_ms\":0"),
                  std::string::npos) << result.output;
    }

    // 2. Arrival-model opt-out with --audio-catch-up-watermark-ms 90 restores catch-up.
    {
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        CadencedPcmSource source;
        source.burst = true;
        source.chunks = 16;
        runtime_send_audio = true;
        runtime_pcm_source = &source;
        runtime_extra_args = {"--audio-playout-ms", "0", "--audio-catch-up-watermark-ms", "90"};
        runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
        const auto result = run_runtime(false, 450, true);
        runtime_sink_override = {};
        runtime_pcm_source = nullptr;
        runtime_send_audio = false;
        runtime_extra_args.clear();
        EXPECT_EQ(result.code, 0) << result.output;
        EXPECT_NE(result.output.find("{\"event\":\"audio_catch_up\",\"frames\":"),
                  std::string::npos) << result.output;
    }

    // 3. Invalid flag combinations exit 2 (usage error).
    const std::vector<std::vector<std::string>> bad_cases{
        {"--audio-catch-up-watermark-ms", "90"},                      // conflicts with default playout 60
        {"--audio-playout-ms", "0", "--audio-catch-up-watermark-ms", "1"},
        {"--audio-playout-ms", "0", "--audio-catch-up-watermark-ms", "19"},
        {"--audio-playout-ms", "0", "--audio-catch-up-watermark-ms", "201"},
        {"--audio-playout-ms", "0", "--audio-catch-up-watermark-ms", "1000"},
        {"--audio-playout-ms", "0", "--video-delay-ms", "60"},        // fixed video hold needs playout > 0
        {"--audio-playout-ms", "181"},                                // exceeds max 180
        {"--video-delay-ms", "181"},
    };
    for (const auto &extra : bad_cases) {
        runtime_extra_args = extra;
        const auto result = run_runtime(false, 50, true);
        runtime_extra_args.clear();
        EXPECT_EQ(result.code, 2) << extra.front();
    }
}

// #228: a blocked sink write neither withholds the phone's credit nor drops
// queued audio for over half a second (#154 measured a 283.6 ms stall), and a
// credit is granted on receipt however deep the buffer is. The former wired
// capacity deferred the third chunk's credit and, 250 ms later, bypassed.
TEST(WiredReceiver, LosslessWorkerQueuesThroughASinkStallWithoutLossOrWithheldCredit) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>(); // every write blocks until released
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    EXPECT_EQ(audio.credit_window(), 1U);
    constexpr std::int64_t kChunkNs = 2048LL * 1'000'000'000LL / 48000LL;
    const auto media = aa::protocol::ChannelRole::media_audio;
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const std::vector<std::byte> media_pcm(8192, std::byte{1});
    const std::vector<std::byte> guidance_pcm(6400, std::byte{2});
    const auto start = steady_ns();
    std::size_t credits = 0;
    const auto submit = [&](aa::protocol::ChannelRole role, std::uint64_t sequence, std::int64_t at,
                            const std::vector<std::byte> &pcm) {
        ASSERT_TRUE(audio.submit({{role, sequence, {at}}, pcm}, {role, 0, sequence, 7}));
        ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{1}));
        ++credits;
    };
    for (std::uint64_t k = 0; k < 14; ++k) { // 600 ms of media
        submit(media, k + 1, start + static_cast<std::int64_t>(k) * kChunkNs, media_pcm);
        if (k % 5 == 0) {
            submit(guidance, k / 5 + 1, start + static_cast<std::int64_t>(k) * kChunkNs, guidance_pcm);
        }
    }
    ASSERT_TRUE(gate->wait_writes(1));
    std::this_thread::sleep_for(std::chrono::milliseconds{400});
    (void)audio.take_completion(std::chrono::steady_clock::now()); // where a bypass would start
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    EXPECT_EQ(credits, 17U);
    EXPECT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    const auto output = capture.release();
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_EQ(output.find("audio_stall_bypass"), std::string::npos) << output;
    EXPECT_EQ(output.find("audio_credit_deferred"), std::string::npos) << output;
    EXPECT_NE(output.find("\"playout_overflows\":0,\"frames_overflowed\":0"), std::string::npos) << output;
    EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
    EXPECT_EQ(report->stats.frames_padded, 0U) << output;
    EXPECT_EQ(report->stats.frames_decoded + report->stats.frames_stretched,
              report->stats.frames_retained + report->stats.frames_compressed) << output;
    EXPECT_FALSE(gate->timed_out);
}

// #228: a prompt alone on a live route is not held forever: the worker wakes
// itself shortly before each piece's slot while media is only late.
TEST(WiredReceiver, LosslessWorkerPlaysAPromptOutWhenMediaStopsArriving) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto media = aa::protocol::ChannelRole::media_audio;
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const auto start = steady_ns();
    ASSERT_TRUE(audio.submit({{media, 1, {start}}, std::vector<std::byte>(8192, std::byte{1})},
                             {media, 0, 1, 7}));
    ASSERT_TRUE(audio.submit({{guidance, 1, {start}}, std::vector<std::byte>(6400, std::byte{2})},
                             {guidance, 0, 1, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    // Played to its end, and no earlier than the hold allows: the last 10 ms
    // piece ends 260 ms after the anchor and waits until 20 ms before its slot.
    EXPECT_GE(steady_ns() - start, 200'000'000);
    ASSERT_TRUE(audio.finish());
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained);
    EXPECT_EQ(report->stats.frames_trimmed, 0U);
    (void)capture.release();
}

// #228: wired video hold (--video-delay-ms match) follows the audio playout offset.
TEST(WiredReceiver, WiredVideoHoldFollowsAudioPlayoutOffset) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    VideoOutlet outlet{log_line_nonblocking, log_media};
    const aa::tools::PlayoutOptions opts{aa::audio::kWiredPlayoutDepth.count / 1'000'000, 0, std::nullopt};
    std::chrono::milliseconds hold{};
    bool follow = false;
    aa::tools::configure_video_hold(outlet, audio, opts, follow, hold);
    EXPECT_TRUE(follow);
    EXPECT_EQ(hold, std::chrono::milliseconds{60});
    const auto arrival = steady_ns();
    // Before first audio write, fallback is the configured 60 ms depth.
    EXPECT_EQ(outlet.presentation_delay_for({arrival}), std::chrono::milliseconds{60});
    // Submit a 3-chunk burst so the audio playout offset rises above 60 ms,
    // and verify the video hold follows the reported audio offset.
    const std::vector<std::byte> pcm(8192, std::byte{1});
    const auto role = aa::protocol::ChannelRole::media_audio;
    for (std::uint64_t seq = 1; seq <= 3; ++seq) {
        ASSERT_TRUE(audio.submit({{role, seq, {arrival}}, pcm}, {role, 0, seq, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    }
    const auto audio_offset = audio.playout_offset_at({arrival + 50'000'000});
    EXPECT_GT(audio_offset, std::chrono::milliseconds{60});
    EXPECT_EQ(outlet.presentation_delay_for({arrival + 50'000'000}), audio_offset);
    ASSERT_TRUE(audio.finish());
    (void)capture.release();
}

// Re-review of #229, P1: the queue is bounded by time, not by packets. A
// conforming phone (one chunk unacknowledged) sends at its own cadence while the
// first write is blocked; the sink then recovers. 4a3f49f filled 32 packet slots,
// withheld the credit and after 250 ms bypassed: of 960-byte packets it lost 32
// of 33 in a 425 ms stall, of A26's 8,192-byte ones 32 of 33 in 1.6 s.
TEST(WiredReceiver, LosslessWorkerLosesNothingInAnyStallTheSinkRecoversFrom) {
    struct Case {
        std::size_t bytes;
        int stall_ms;
    };
    for (const Case c : {Case{960, 425}, Case{960, 1600}, Case{384, 425}, Case{8192, 1600}, Case{8192, 1850}}) {
        SCOPED_TRACE(std::to_string(c.bytes) + " bytes, " + std::to_string(c.stall_ms) + " ms");
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->first_write_delay = std::chrono::milliseconds{c.stall_ms};
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(c.bytes, std::byte{1});
        const auto packet_ns = static_cast<std::int64_t>(c.bytes) * 1'000'000'000 / 192'000;
        const auto start = steady_ns();
        std::uint64_t sent = 0;
        bool credit = true;
        bool last = false;
        while (!last) {
            const auto due = start + static_cast<std::int64_t>(sent) * packet_ns;
            std::this_thread::sleep_for(std::chrono::nanoseconds{due - steady_ns()});
            while (!credit && steady_ns() - start < 3'000'000'000) {
                credit = audio.take_completion(std::chrono::steady_clock::now() +
                                               std::chrono::milliseconds{5}).has_value();
            }
            ASSERT_TRUE(credit) << sent;
            last = steady_ns() - start > c.stall_ms * 1'000'000LL + 20'000'000;
            ++sent;
            ASSERT_TRUE(audio.submit({{role, sent, {due}}, pcm}, {role, 0, sent, 7}));
            credit = audio.take_completion(std::chrono::steady_clock::now()).has_value();
        }
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
        EXPECT_FALSE(audio.failure());
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(output.find("audio_stall_bypass"), std::string::npos) << output;
        EXPECT_EQ(output.find("audio_credit_deferred"), std::string::npos) << output;
        EXPECT_EQ(report->stats.frames_decoded, sent * c.bytes / 4) << output;
        EXPECT_EQ(report->stats.frames_decoded + report->stats.frames_stretched,
                  report->stats.frames_retained + report->stats.frames_compressed) << output;
        EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
        EXPECT_FALSE(gate->timed_out);
    }
}

// The other side of that line (#60): a write that never returns must not end the
// session. Below the emergency bound a withheld credit waits; past it the worker
// drops, ACKs and reports. A one second bound and queue keep the test short.
TEST(WiredReceiver, LosslessWorkerBypassesOnlyASinkStuckBeyondTheEmergencyBound) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->write_timeout = std::chrono::milliseconds{10'000};
    auto config = pcm_router_config();
    config.playout.emergency_backlog = aa::core::Nanoseconds{1'000'000'000};
    config.sink_write_timeout = aa::core::Milliseconds{0};
    ConcreteAudioRenderWorker audio{config, gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(19'200, std::byte{1}); // 100 ms
    const auto start = steady_ns();
    std::uint64_t sent = 0;
    // Without pacing the queue (1.4 s) fills in an instant: no credit is left.
    std::int64_t withheld = 0;
    while (withheld == 0 && sent < 40) {
        ++sent;
        ASSERT_TRUE(audio.submit({{role, sent, {start}}, pcm}, {role, 0, sent, 7}));
        if (!audio.take_completion(std::chrono::steady_clock::now())) { withheld = steady_ns(); }
    }
    EXPECT_EQ(sent, 14U); // 1.4 s: the 14th leaves no room for another envelope
    // 600 ms of withheld credit is latency, not loss.
    while (steady_ns() - start < 900'000'000) {
        EXPECT_FALSE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{20}));
    }
    // Past the bound the session goes on without the sink.
    const auto deadline = start + 2'000'000'000;
    bool released = false;
    while (!released && steady_ns() < deadline) {
        released = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{20}).has_value();
    }
    EXPECT_TRUE(released);
    EXPECT_GE(steady_ns() - start, 1'000'000'000);
    ASSERT_TRUE(audio.submit({{role, sent + 1, {steady_ns()}}, pcm}, {role, 0, sent + 1, 7}));
    ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
    EXPECT_FALSE(audio.failure());
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_TRUE(audio.finish());
    const auto output = capture.release();
    EXPECT_NE(output.find("\"phase\":\"begin\",\"trigger\":\"credit_wait\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"outcome\":\"write_returned\""), std::string::npos) << output;
}

// Re-review of #229, P1: the phone stops a stream right after its last ACK. All
// it sent plays out: a whole prompt held for the media slot (4a3f49f cancelled
// 9,502 of its 9,600 frames), and a media backlog.
TEST(WiredReceiver, LosslessStopPlaysOutEverythingAccepted) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto media = aa::protocol::ChannelRole::media_audio;
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const std::vector<std::byte> media_pcm(8192, std::byte{1});
    const std::vector<std::byte> prompt(6400, std::byte{2});
    const auto ack = [&] {
        return audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100});
    };
    const auto start = steady_ns();
    ASSERT_TRUE(audio.submit({{media, 1, {start}}, media_pcm}, {media, 0, 1, 7}));
    ASSERT_TRUE(ack());
    ASSERT_TRUE(gate->wait_writes(1)); // the media parent is rendered
    ASSERT_TRUE(audio.submit({{guidance, 2, {start}}, prompt}, {guidance, 0, 1, 7}));
    ASSERT_TRUE(ack());
    audio.invalidate(guidance, 1); // AV_STOP
    // The next prompt, in a new session of the channel, right away.
    ASSERT_TRUE(audio.submit({{guidance, 3, {steady_ns()}}, prompt}, {guidance, 1, 1, 8}));
    ASSERT_TRUE(ack());
    audio.invalidate(guidance, 2);
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    // A deep media buffer, then stop: the rest plays out as well.
    const auto burst = steady_ns();
    for (std::uint64_t k = 0; k < 8; ++k) {
        ASSERT_TRUE(audio.submit({{media, 4 + k, {burst}}, media_pcm}, {media, 0, 2 + k, 7}));
        ASSERT_TRUE(ack());
    }
    audio.invalidate(media, 1);
    EXPECT_FALSE(audio.take_completion(std::chrono::steady_clock::now())); // no stale ACK
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    EXPECT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    const auto output = capture.release();
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_GE(report->stats.frames_retained, 9U * 2048U + 2U * 9598U) << output;
    EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained) << output;
    EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
    EXPECT_EQ(output.find("audio_stop_discarded"), std::string::npos) << output;
}

// Rapid stop/start cycles each bring a fresh credit; what cannot be kept without
// refusing the new stream is cancelled and reported, never a failed session.
TEST(WiredReceiver, LosslessStopAlwaysLeavesRoomForTheNextStream) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>(); // the sink is blocked throughout
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto media = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(19'200, std::byte{1});
    for (std::uint64_t cycle = 0; cycle < 120; ++cycle) {
        ASSERT_TRUE(audio.submit({{media, cycle + 1, {steady_ns()}}, pcm}, {media, cycle, 1, 7})) << cycle;
        audio.invalidate(media, cycle + 1);
    }
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    EXPECT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    EXPECT_NE(capture.release().find("{\"event\":\"audio_stop_discarded\",\"role\":"), std::string::npos);
}

// The receiver's own shutdown: what was accepted plays out (bounded), instead of
// being cancelled before the final flush.
TEST(WiredReceiver, LosslessShutdownPlaysOutEverythingAccepted) {
    ReceiverLogScope logging{g_running};
    for (const bool stuck : {false, true}) {
        SCOPED_TRACE(stuck);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        if (stuck) { gate->write_timeout = std::chrono::milliseconds{300}; }
        else { gate->release(); }
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto media = aa::protocol::ChannelRole::media_audio;
        const auto guidance = aa::protocol::ChannelRole::guidance_audio;
        const auto start = steady_ns();
        ASSERT_TRUE(audio.submit({{media, 1, {start}}, std::vector<std::byte>(8192, std::byte{1})},
                                 {media, 0, 1, 7}));
        ASSERT_TRUE(audio.submit({{guidance, 2, {start}}, std::vector<std::byte>(6400, std::byte{2})},
                                 {guidance, 0, 1, 7}));
        ASSERT_TRUE(gate->wait_writes(1));
        const auto finished = audio.finish();
        // Bounded by the sink's write deadline and kStopDrain.
        EXPECT_LT(steady_ns() - start, 3'000'000'000);
        EXPECT_EQ(finished.has_value(), !stuck);
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        if (!stuck) { EXPECT_GE(report->stats.frames_retained, 2048U + 9598U); }
        EXPECT_EQ(gate->destroyed, 1U);
        (void)capture.release();
    }
}

// Third review of #229, P2: the worker is idle and its queue empty, but the decoder
// still holds the end of a prompt that is yet to play. 07b82f0 cancelled it without
// a word (9,502 of 9,598 frames).
TEST(WiredReceiver, LosslessShutdownPlaysWhatOnlyTheDecoderHolds) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    ASSERT_TRUE(audio.submit({{guidance, 1, {steady_ns()}}, std::vector<std::byte>(6400, std::byte{2})},
                             {guidance, 0, 1, 7}));
    ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.finish());
    const auto output = capture.release();
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_GE(report->stats.frames_retained, 9'598U) << output;
    EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained) << output;
    EXPECT_EQ(output.find("audio_stop_discarded"), std::string::npos) << output;
    EXPECT_EQ(gate->drains, 1U);
}

namespace {

// Every write takes `write`, the end of stream `eos` (it fails when the worker
// leaves it less).
struct SlowSinkState {
    std::chrono::milliseconds write{};
    std::chrono::milliseconds eos{};
    std::atomic<std::size_t> writes{};
    std::atomic<std::int64_t> last_write_started{};
    std::atomic<std::int64_t> drain_timeout_ms{-1};
};

class SlowRenderSink final : public aa::audio::detail::ObservedAudioSink {
  public:
    explicit SlowRenderSink(std::shared_ptr<SlowSinkState> state) : state_(std::move(state)) {}
    aa::core::Result<void> write(const aa::audio::MixedChunk &) override {
        state_->last_write_started = steady_ns();
        ++state_->writes;
        std::this_thread::sleep_for(state_->write);
        return {};
    }
    aa::core::Result<void> drain(aa::core::Milliseconds timeout) override {
        state_->drain_timeout_ms = timeout.count;
        std::this_thread::sleep_for(std::min(state_->eos, std::chrono::milliseconds{timeout.count}));
        if (state_->eos.count() > timeout.count) { return aa::Error{aa::ErrorCode::timeout}; }
        return {};
    }
    aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    aa::audio::RenderBarrierStats render_stats() const override { return {}; }
  private:
    std::shared_ptr<SlowSinkState> state_;
};

} // namespace

// Sol's delta review of 25df492: the write that fails during a shutdown is all that was
// left, a decoder tail without a job, and 25df492 lost its 96 frames without a word.
// So is one with jobs behind it accounted for.
TEST(WiredReceiver, LosslessShutdownReportsWhatAFailedWriteLoses) {
    ReceiverLogScope logging{g_running};
    for (const bool tail_only : {true, false}) {
        SCOPED_TRACE(tail_only);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        if (tail_only) { gate->release(); }
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = tail_only ? aa::protocol::ChannelRole::guidance_audio
                                    : aa::protocol::ChannelRole::media_audio;
        const auto start = steady_ns();
        const std::uint64_t parents = tail_only ? 1 : 100; // more than the router takes at once
        for (std::uint64_t k = 0; k < parents; ++k) {
            ASSERT_TRUE(audio.submit({{role, k + 1, {start}}, std::vector<std::byte>(tail_only ? 6400 : 1920, std::byte{2})},
                                     {role, 0, k + 1, 7}));
        }
        if (tail_only) { ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2})); }
        else { ASSERT_TRUE(gate->wait_writes(1)); }
        {
            std::lock_guard lock(gate->mutex);
            gate->fail_write = true;
        }
        audio.stop();
        gate->release();
        EXPECT_FALSE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        // All of it is either retained or in the record.
        const auto accepted = tail_only ? std::uint64_t{9'598} : 100U * 480U;
        const auto lost = accepted - report->stats.frames_retained;
        EXPECT_GT(lost, 0U);
        EXPECT_NE(output.find("{\"event\":\"audio_stop_discarded\",\"role\":null,\"chunks\":" +
                              std::to_string(parents) + ",\"frames\":" + std::to_string(lost)),
                  std::string::npos) << lost << " " << output;
    }
}

// Sol's delta review of d877a45: a write of another role fails during the stop. A
// prompt's decoder tail was dropped uncounted once its slot had passed.
TEST(WiredReceiver, LosslessShutdownReportsALateDecoderTailBehindAFailedWrite) {
    ReceiverLogScope logging{g_running};
    for (const auto held : {std::chrono::milliseconds{0}, std::chrono::milliseconds{400}}) {
        SCOPED_TRACE(held.count());
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto media = aa::protocol::ChannelRole::media_audio;
        const auto guidance = aa::protocol::ChannelRole::guidance_audio;
        ASSERT_TRUE(audio.submit({{guidance, 1, {steady_ns()}}, std::vector<std::byte>(6400, std::byte{2})},
                                 {guidance, 0, 1, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        std::size_t before = 0;
        {
            std::lock_guard lock(gate->mutex);
            gate->released = false;
            gate->fail_write = true;
            before = gate->writes;
        }
        ASSERT_TRUE(audio.submit({{media, 2, {steady_ns()}}, std::vector<std::byte>(8192, std::byte{1})},
                                 {media, 0, 1, 7}));
        ASSERT_TRUE(gate->wait_writes(before + 1));
        audio.stop();
        std::this_thread::sleep_for(held);
        gate->release();
        EXPECT_FALSE(audio.finish());
        const auto output = capture.release();
        EXPECT_NE(output.find("{\"event\":\"audio_stop_discarded\",\"role\":null,\"chunks\":1,\"frames\":" +
                              std::to_string(2'048 + 96)),
                  std::string::npos) << output;
    }
}

// Sol's delta review of d877a45: a resampler needs more than a frame or two before it
// gives any output. d877a45 decoded the packets of a slot one by one and gave up on the
// first (timeout after 502 ms, fatal). `alone`: each reaches the router on its own.
TEST(WiredReceiver, LosslessWorkerPlaysVoicePacketsTooShortToResample) {
    struct Case {
        aa::protocol::ChannelRole role;
        std::uint64_t packets;
        bool alone;
    };
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    for (const Case c : {Case{guidance, 64, false}, Case{aa::protocol::ChannelRole::system_audio, 64, false},
                         Case{guidance, 20, false}, Case{guidance, 400, false}, Case{guidance, 100, true}}) {
        SCOPED_TRACE(std::to_string(c.packets) + (c.alone ? " alone" : "") + " role " +
                     std::to_string(static_cast<unsigned>(c.role)));
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->write_timeout = std::chrono::milliseconds{30'000};
        if (c.alone) { gate->release(); }
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto media = aa::protocol::ChannelRole::media_audio;
        const auto start = steady_ns();
        std::uint64_t sequence = 0;
        if (!c.alone) {
            ASSERT_TRUE(audio.submit({{media, ++sequence, {start}}, std::vector<std::byte>(8192, std::byte{1})},
                                     {media, 0, 1, 7}));
            ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
            ASSERT_TRUE(gate->wait_writes(1));
        }
        for (std::uint64_t k = 0; k < c.packets; ++k) {
            const auto at = start + static_cast<std::int64_t>(k) * 62'500;
            ASSERT_TRUE(audio.submit({{c.role, ++sequence, {at}}, std::vector<std::byte>(2, std::byte{2})},
                                     {c.role, 0, 1'000 + k, 7}));
            const auto done = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100});
            ASSERT_TRUE(done);
            EXPECT_EQ(done->sequence, 1'000 + k);
            if (c.alone) { ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2})) << k; }
        }
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        const auto &stats = report->stats;
        // The resampler keeps two output frames of every stream.
        EXPECT_EQ(stats.frames_decoded, (c.alone ? 0U : 2'048U) + c.packets * 3 - 2) << output;
        EXPECT_EQ(stats.frames_decoded, stats.frames_retained) << output;
        EXPECT_EQ(output.find("audio_stop_discarded"), std::string::npos) << output;
        EXPECT_EQ(stats.playout_anchors, c.alone ? 1U : 2U) << output;
        EXPECT_EQ(stats.playout_underruns, 0U) << output;
    }
}

// Sol's delta review of d877a45: only a shared slot's first packet has an admission
// record, which d877a45 also reported for a later one's failure.
TEST(WiredReceiver, LosslessSharedPacketsFailureKeepsItsOwnAdmission) {
    ReceiverLogScope logging{g_running};
    for (const bool later : {false, true}) {
        SCOPED_TRACE(later);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto start = steady_ns();
        const auto submit = [&](std::uint64_t sequence, std::int64_t at, std::size_t bytes) {
            ASSERT_TRUE(audio.submit({{role, sequence, {at}}, std::vector<std::byte>(bytes, std::byte{1})},
                                     {role, 0, 1'000 + sequence, 7}));
        };
        ASSERT_NO_FATAL_FAILURE(submit(1, start, 8192));
        ASSERT_TRUE(gate->wait_writes(1));
        ASSERT_NO_FATAL_FAILURE(submit(2, later ? start : -1, 64));
        ASSERT_NO_FATAL_FAILURE(submit(3, later ? -1 : start, 64));
        EXPECT_EQ(audio.worker_observation_for_test().queue.queued_by_role[0], 2U); // shared
        gate->release();
        EXPECT_FALSE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}) && !audio.failure());
        const auto context = audio.failure_context();
        ASSERT_TRUE(context);
        EXPECT_EQ(context->origin, AudioFailureOrigin::router_submit);
        ASSERT_TRUE(context->parent);
        EXPECT_EQ(context->parent->message_sequence, later ? 3U : 2U);
        EXPECT_EQ(context->parent->delivery.sequence, later ? 1'003U : 1'002U);
        EXPECT_EQ(context->worker.admission.has_value(), !later);
        if (context->worker.admission) {
            EXPECT_EQ(context->worker.admission->parent.delivery, context->parent->delivery);
        }
        EXPECT_FALSE(audio.finish());
        (void)capture.release();
    }
}

// The receiver's teardown order: the session thread stops the worker, then the
// session resets every AV channel, then the main thread finishes the worker. That
// reset is no reason to drop what is playing out (07b82f0 cancelled all of it).
TEST(WiredReceiver, LosslessShutdownPlaysOutThroughTheSessionsChannelReset) {
    ReceiverLogScope logging{g_running};
    for (const bool idle : {false, true}) { // idle: only the decoder holds something
        SCOPED_TRACE(idle);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        if (idle) { gate->release(); }
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto media = aa::protocol::ChannelRole::media_audio;
        const auto guidance = aa::protocol::ChannelRole::guidance_audio;
        const auto start = steady_ns();
        ASSERT_TRUE(audio.submit({{guidance, 1, {start}}, std::vector<std::byte>(6400, std::byte{2})},
                                 {guidance, 0, 1, 7}));
        if (!idle) {
            for (std::uint64_t k = 0; k < 4; ++k) {
                ASSERT_TRUE(audio.submit({{media, k + 1, {start}}, std::vector<std::byte>(8192, std::byte{1})},
                                         {media, 0, k + 1, 7}));
            }
            ASSERT_TRUE(gate->wait_writes(1)); // the sink is blocked at the stop
        } else {
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        }
        audio.stop();
        for (const auto role : {media, guidance, aa::protocol::ChannelRole::system_audio}) {
            audio.invalidate(role, 1);
        }
        gate->release();
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_GE(report->stats.frames_retained, 9'598U + (idle ? 0U : 4U * 2048U)) << output;
        EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained) << output;
        EXPECT_EQ(output.find("audio_stop_discarded"), std::string::npos) << output;
    }
}

// Third review of #229, P2: playing out and the sink's end of stream share one 2 s
// deadline. 07b82f0 started a write just before it and gave the end of stream 2 s
// of its own: two writes of 1.75 s took finish() 3.5 s, plus the end of stream.
TEST(WiredReceiver, LosslessShutdownSharesOneDeadlineAcrossWritesAndEndOfStream) {
    ReceiverLogScope logging{g_running};
    struct Case {
        int write_ms;
        int eos_ms;
        bool plays_all;
        bool clean;
    };
    for (const Case c : {Case{1750, 0, false, true},  // the next cannot end in time
                         Case{300, 250, false, true}, // deep: cut with time left for the end of stream
                         Case{20, 250, true, true},   // all of it plays
                         Case{20, 5000, true, false}}) { // the end of stream never comes
        SCOPED_TRACE(std::to_string(c.write_ms) + "/" + std::to_string(c.eos_ms));
        StdoutCaptureGuard capture;
        auto state = std::make_shared<SlowSinkState>();
        state->write = std::chrono::milliseconds{c.write_ms};
        state->eos = std::chrono::milliseconds{c.eos_ms};
        ConcreteAudioRenderWorker audio{pcm_router_config(), [state](const auto &config) {
            return aa::audio::detail::open_router_with_sink_for_test(
                config, std::make_unique<SlowRenderSink>(state));
        }};
        ASSERT_TRUE(audio.ready());
        const auto media = aa::protocol::ChannelRole::media_audio;
        const auto start = steady_ns();
        for (std::uint64_t k = 0; k < 12; ++k) {
            ASSERT_TRUE(audio.submit({{media, k + 1, {start}}, std::vector<std::byte>(8192, std::byte{1})},
                                     {media, 0, k + 1, 7}));
            ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
        }
        while (state->writes == 0 && steady_ns() - start < 1'000'000'000) { std::this_thread::yield(); }
        const auto stopped = steady_ns();
        const auto finished = audio.finish();
        const auto took = steady_ns() - stopped;
        EXPECT_LT(took, 2'150'000'000);
        EXPECT_EQ(finished.has_value(), c.clean);
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->stats.frames_retained == 12U * 2048U, c.plays_all) << output;
        EXPECT_EQ(output.find("{\"event\":\"audio_stop_discarded\",\"role\":null,\"chunks\":") == std::string::npos,
                  c.plays_all) << output;
        // No write started that its predecessor says could not end 400 ms before.
        EXPECT_LE(state->last_write_started - stopped + c.write_ms * 1'000'000LL,
                  std::max(1'600, c.write_ms) * 1'000'000LL + 50'000'000);
        // The end of stream got what was left.
        EXPECT_GE(state->drain_timeout_ms, 1);
        EXPECT_LE(state->drain_timeout_ms, 2'000 - (state->last_write_started - stopped) / 1'000'000 - c.write_ms + 50);
    }
}

// Third review of #229, P2: credits are granted on receipt up to the time budget at
// any packet size. 07b82f0 ran out of its 4,400 slots at the 4,400th packet, 1.47 s
// of 64-byte ones (16 frames), and withheld that credit. Nothing is lost, and the
// slots stay bounded.
TEST(WiredReceiver, LosslessWorkerGrantsOnReceiptAtAnyPacketSize) {
    struct Case {
        std::size_t bytes;
        std::uint64_t packets;
        std::size_t most_jobs;
        std::size_t most_writes;
    };
    // Up to 1.85 s each, in an instant: the sink is blocked throughout. Every packet
    // keeps its own placement, but they are written about 4 ms at a time: d877a45 wrote
    // each on its own, too many to play in real time (it cut 70% of the 4 B case).
    for (const Case c : {Case{64, 5'550, 600, 500}, Case{4, 24'000, 200, 150},
                         Case{188, 1'880, 600, 600}, Case{192, 1'850, 1'850, 500}}) {
        SCOPED_TRACE(c.bytes);
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->write_timeout = std::chrono::milliseconds{30'000};
        ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto start = steady_ns();
        std::uint64_t withheld = 0;
        std::uint64_t sent = 0;
        std::uint64_t frames = 0;
        const auto send = [&](std::size_t bytes) {
            const auto at = start + static_cast<std::int64_t>(frames) * 1'000'000'000 / 48'000;
            frames += bytes / 4;
            ++sent;
            ASSERT_TRUE(audio.submit({{role, sent, {at}}, std::vector<std::byte>(bytes, std::byte{1})},
                                     {role, 0, sent, 7}));
            if (!audio.take_completion(std::chrono::steady_clock::now())) { ++withheld; }
        };
        send(c.bytes);
        ASSERT_TRUE(gate->wait_writes(1));
        while (sent < c.packets && withheld == 0) { ASSERT_NO_FATAL_FAILURE(send(c.bytes)); }
        EXPECT_EQ(withheld, 0U) << sent;
        const auto jobs = audio.worker_observation_for_test().queue.queued_by_role[0];
        EXPECT_LE(jobs, c.most_jobs);
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{30}));
        EXPECT_FALSE(audio.failure());
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(output.find("audio_stall_bypass"), std::string::npos) << output;
        EXPECT_LE(gate->writes, c.most_writes);
        EXPECT_EQ(report->stats.frames_decoded, sent * c.bytes / 4) << output;
        EXPECT_EQ(report->stats.frames_trimmed, 0U) << output;
        EXPECT_EQ(report->stats.frames_decoded + report->stats.frames_stretched,
                  report->stats.frames_retained + report->stats.frames_compressed) << output;
    }
}

// The slots never run out before the time budget does, whatever mix of packet
// sizes: a 1 ms packet always opens a slot, so its tiny neighbours must not
// (07b82f0 withheld the credit at half the budget). A stop in between is not
// joined. A 1.4 s budget keeps the test short.
TEST(WiredReceiver, LosslessWorkerSlotsLastAsLongAsTheTimeBudget) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->write_timeout = std::chrono::milliseconds{30'000};
    auto config = pcm_router_config();
    config.playout.emergency_backlog = aa::core::Nanoseconds{1'000'000'000};
    config.sink_write_timeout = aa::core::Milliseconds{0};
    ConcreteAudioRenderWorker audio{config, gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const auto start = steady_ns();
    const std::array<std::size_t, 2> sizes{192, 4};
    std::uint64_t sent = 0;
    std::size_t bytes = 0;
    std::uint64_t generation = 0;
    std::size_t withheld_at = 0;
    while (withheld_at == 0 && bytes < 19'200 * 14) {
        const auto size = sizes[sent % sizes.size()];
        const auto at = start + static_cast<std::int64_t>(bytes) * 1'000'000'000 / 192'000;
        ++sent;
        bytes += size;
        ASSERT_TRUE(audio.submit({{role, sent, {at}}, std::vector<std::byte>(size, std::byte{1})},
                                 {role, generation, sent, 7}));
        if (!audio.take_completion(std::chrono::steady_clock::now())) { withheld_at = bytes; }
        if (sent == 3) { ASSERT_TRUE(gate->wait_writes(1)); }
        if (sent == 1'000) { audio.invalidate(role, ++generation); }
    }
    // 1.4 s less the envelope the next credit reserves.
    EXPECT_GE(withheld_at, 19'200U * 13U);
    EXPECT_LE(withheld_at, 19'200U * 13U + 1'000U);
    // Both sides of the stop: two streams.
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{30}));
    ASSERT_TRUE(audio.finish());
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    EXPECT_EQ(report->stats.playout_anchors, 2U);
    EXPECT_EQ(report->stats.frames_decoded, bytes / 4);
    (void)capture.release();
}

// Bot review of #229 at 25df492: packets that share a job keep their receipts, so the
// 2 s bound cuts by each packet's own. 25df492 took 100 single frames 3 ms apart as
// one 2.08 ms job with the first one's receipt and cut them all. The sink blocks until the first waiting packet is `head_ms` old.
TEST(WiredReceiver, LosslessBoundCutsOnlyTheStalePartOfSpacedShortPackets) {
    struct Case {
        std::size_t bytes;
        std::int64_t spacing_ns;
        std::uint64_t packets;
        std::int64_t head_ms;
        double cut_frames;
        std::size_t most_jobs;
    };
    for (const Case c : {Case{4, 3'000'000, 100, 2'100, 34.0, 1},       // from 2,100 to 1,803 ms old
                         Case{4, 1'500'000, 100, 2'090, 60.0, 1},
                         Case{64, 333'333, 300, 2'020, 960.0, 25}}) { // contiguous: 4 ms to a job
        SCOPED_TRACE(std::to_string(c.bytes) + " B, " + std::to_string(c.spacing_ns) + " ns apart");
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->write_timeout = std::chrono::milliseconds{30'000};
        const auto start = steady_ns();
        std::atomic<std::int64_t> clock{start};
        auto config = pcm_router_config();
        config.clock = [&clock] { return aa::core::Nanoseconds{clock.load()}; };
        ConcreteAudioRenderWorker audio{config, gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto submit = [&](std::uint64_t sequence, std::int64_t at, std::size_t bytes) {
            ASSERT_TRUE(audio.submit({{role, sequence, {at}}, std::vector<std::byte>(bytes, std::byte{1})},
                                     {role, 0, sequence, 7}));
            ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
        };
        ASSERT_NO_FATAL_FAILURE(submit(1, start, 8192));
        ASSERT_TRUE(gate->wait_writes(1));
        const auto first = start + 10'000'000;
        for (std::uint64_t k = 0; k < c.packets; ++k) {
            ASSERT_NO_FATAL_FAILURE(submit(k + 2, first + static_cast<std::int64_t>(k) * c.spacing_ns, c.bytes));
        }
        EXPECT_LE(audio.worker_observation_for_test().queue.queued_by_role[0], c.most_jobs + 1);
        clock = first + (c.head_ms - 20) * 1'000'000; // the retime adds its 20 ms of lead
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{5}));
        EXPECT_FALSE(audio.failure());
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->stats.playout_retimes, 1U) << output;
        EXPECT_EQ(report->stats.frames_trimmed, report->stats.frames_overflowed) << output;
        EXPECT_NEAR(static_cast<double>(report->stats.frames_overflowed), c.cut_frames, 1.0) << output;
        EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained + report->stats.frames_trimmed) << output;
    }
}

// Sol's delta review of 25df492: two 47-frame packets behind 20 x 100 ms, around the
// bound. One job with the first one's receipt kept the second 2,000.99 ms after its
// own (equal stamps), and cut it 1,999.1 ms after it (57.0 and 60.9 ms).
TEST(WiredReceiver, LosslessBoundGoesByEachSharedPacketsReceipt) {
    struct Case {
        std::int64_t first_us;
        std::int64_t second_us;
        double cut_frames;
        std::int64_t marked_frames;
    };
    for (const Case c : {Case{59'050, 59'050, 92.0, 0}, Case{57'000, 60'900, 47.0, 47}}) {
        SCOPED_TRACE(c.second_us);
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->write_timeout = std::chrono::milliseconds{30'000};
        const auto start = steady_ns();
        auto config = pcm_router_config();
        config.clock = [start] { return aa::core::Nanoseconds{start}; };
        ConcreteAudioRenderWorker audio{config, gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto submit = [&](std::uint64_t sequence, std::int64_t at, std::size_t bytes, std::byte value) {
            ASSERT_TRUE(audio.submit({{role, sequence, {at}}, std::vector<std::byte>(bytes, value)},
                                     {role, 0, sequence, 7}));
            const auto done = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100});
            ASSERT_TRUE(done);
            EXPECT_EQ(done->sequence, sequence);
        };
        for (std::uint64_t k = 0; k < 20; ++k) { ASSERT_NO_FATAL_FAILURE(submit(k + 1, start, 19'200, std::byte{1})); }
        ASSERT_TRUE(gate->wait_writes(1));
        ASSERT_NO_FATAL_FAILURE(submit(21, start + c.first_us * 1'000, 188, std::byte{2}));
        ASSERT_NO_FATAL_FAILURE(submit(22, start + c.second_us * 1'000, 188, std::byte{3}));
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{5}));
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        EXPECT_NEAR(static_cast<double>(report->stats.frames_overflowed), c.cut_frames, 1.0) << output;
        EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained + report->stats.frames_overflowed);
        std::int64_t marked = 0;
        for (const auto &piece : gate->pcm) { marked += std::count(piece.begin(), piece.end(), std::byte{3}); }
        EXPECT_EQ(marked / 4, c.marked_frames) << output;
    }
}

// Bot review of #229 at 738aac0, P2: resampled voice keeps each source's receipt.
// 16 kHz guidance or system packets of one frame each, 3 ms apart: `old_packets`
// of them alone (too short to resample, so retired without output), then the rest
// behind a blocked sink, in one 64-packet slot or more. 738aac0 gave the first
// output of a decode to the earliest run that had any, and the audio of parents
// that had none went by a later receipt: stale audio played past the 2 s bound.
// Each packet's value says which it was, so every frame that plays is checked
// against its own packet's receipt. The 2,250 ms case also checks that a stall
// longer than the bound triggers a retime before any of the voice is written.
TEST(WiredReceiver, LosslessBoundJudgesResampledVoiceByEachSourcesReceipt) {
    struct Case {
        aa::protocol::ChannelRole role;
        double gain;
        std::uint64_t old_packets;
        std::uint64_t new_packets;
        std::int64_t head_ms;
        std::uint64_t cut_packets;
    };
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const auto system = aa::protocol::ChannelRole::system_audio;
    for (const Case c : {Case{guidance, 1.0, 20, 44, 2'030, 10}, Case{system, 0.5, 20, 44, 2'030, 10},
                         Case{guidance, 1.0, 20, 108, 2'030, 10}, Case{guidance, 1.0, 39, 89, 2'090, 30},
                         Case{guidance, 1.0, 0, 64, 2'100, 34}, Case{guidance, 1.0, 0, 128, 2'100, 34},
                         Case{guidance, 1.0, 0, 128, 2'250, 84},
                         Case{guidance, 1.0, 20, 44, 1'950, 0}}) {
        SCOPED_TRACE(std::to_string(c.old_packets) + "+" + std::to_string(c.new_packets) + " role " +
                     std::to_string(static_cast<unsigned>(c.role)) + " head " + std::to_string(c.head_ms));
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->write_timeout = std::chrono::milliseconds{30'000};
        const auto start = steady_ns();
        std::atomic<std::int64_t> clock{start};
        auto config = pcm_router_config();
        config.clock = [&clock] { return aa::core::Nanoseconds{clock.load()}; };
        ConcreteAudioRenderWorker audio{config, gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        std::uint64_t sequence = 0;
        const auto submit = [&](aa::protocol::ChannelRole role, std::int64_t at, std::vector<std::byte> payload) {
            ++sequence;
            ASSERT_TRUE(audio.submit({{role, sequence, {at}}, std::move(payload)}, {role, 0, sequence, 7}));
            ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
        };
        const auto first = start + 10'000'000;
        const auto packet_at = [&](std::uint64_t k) { return first + static_cast<std::int64_t>(k) * 3'000'000; };
        // Packet k is one frame of 1,000 + 100 k: a ramp, which resampling keeps.
        const auto packet = [](std::uint64_t k) {
            const auto value = static_cast<std::uint16_t>(1'000 + 100 * k);
            return std::vector<std::byte>{std::byte(value & 0xFF), std::byte(value >> 8)};
        };
        for (std::uint64_t k = 0; k < c.old_packets; ++k) {
            ASSERT_NO_FATAL_FAILURE(submit(c.role, packet_at(k), packet(k)));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2})) << k;
        }
        EXPECT_EQ(gate->writes, 0U); // none of it has played
        ASSERT_NO_FATAL_FAILURE(submit(aa::protocol::ChannelRole::media_audio, start, std::vector<std::byte>(8192)));
        ASSERT_TRUE(gate->wait_writes(1));
        for (std::uint64_t k = c.old_packets; k < c.old_packets + c.new_packets; ++k) {
            ASSERT_NO_FATAL_FAILURE(submit(c.role, packet_at(k), packet(k)));
        }
        clock = first + (c.head_ms - 20) * 1'000'000; // the retime adds its 20 ms of lead
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{5}));
        EXPECT_FALSE(audio.failure());
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        const auto &stats = report->stats;
        EXPECT_EQ(stats.playout_retimes, 1U) << output;
        EXPECT_EQ(stats.frames_trimmed, stats.frames_overflowed) << output;
        EXPECT_EQ(stats.frames_decoded, stats.frames_retained + stats.frames_overflowed) << output;
        // The resampler shifts a frame by under one packet: a packet's age is
        // known to within 3 ms.
        EXPECT_NEAR(static_cast<double>(stats.frames_overflowed), static_cast<double>(c.cut_packets * 3), 4.0)
            << output;
        std::int64_t oldest_ms = INT64_MIN;
        std::optional<std::uint64_t> first_packet;
        std::int64_t played = 0;
        for (std::size_t piece = 0; piece < gate->pcm.size(); ++piece) {
            const auto &pcm = gate->pcm[piece];
            for (std::size_t at = 0; at + 4 <= pcm.size(); at += 4) {
                const auto sample = static_cast<std::int16_t>(static_cast<std::uint16_t>(pcm[at]) |
                                                              static_cast<std::uint16_t>(pcm[at + 1]) << 8);
                const auto level = static_cast<double>(sample) / c.gain;
                if (level < 950.0) { continue; } // media (silence)
                const auto k = static_cast<std::uint64_t>(std::max(0.0, std::round((level - 1'000.0) / 100.0)));
                if (!first_packet) { first_packet = k; }
                ++played;
                const auto plays = gate->timestamps[piece].count + static_cast<std::int64_t>(at / 4) * 1'000'000'000 / 48'000;
                oldest_ms = std::max(oldest_ms, (plays - packet_at(k)) / 1'000'000);
            }
        }
        ASSERT_TRUE(first_packet) << output;
        // Nothing plays more than the bound after its own packet's receipt, and
        // only what had to go was cut: playing starts at the first packet inside it.
        EXPECT_LE(oldest_ms, 2'003) << output;
        EXPECT_NEAR(static_cast<double>(*first_packet), static_cast<double>(c.cut_packets), 1.0) << output;
        EXPECT_GE(played + 4, static_cast<std::int64_t>((c.old_packets + c.new_packets - c.cut_packets) * 3 - 2))
            << output;
    }
}

// Bot review of #229 at 738aac0, P2: a fresh voice stream whose packets were all too
// short to resample still plays when the stop comes after its playout target. 738aac0
// dropped all of it as a late decoder tail although none of it had played.
TEST(WiredReceiver, LosslessDelayedStopPlaysAVoiceStreamTooShortToResample) {
    struct Case {
        aa::protocol::ChannelRole role;
        std::uint64_t packets;
        std::int64_t stop_after_ms;
        bool after_media;
    };
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    for (const Case c : {Case{guidance, 20, 100, false}, Case{aa::protocol::ChannelRole::system_audio, 20, 100, false},
                         Case{guidance, 20, 500, false}, Case{guidance, 39, 500, false},
                         Case{aa::protocol::ChannelRole::system_audio, 20, 1'900, false},
                         Case{guidance, 20, 100, true}, Case{guidance, 1, 1'000, true}, Case{guidance, 20, 1'900, true}}) {
        SCOPED_TRACE(std::to_string(c.packets) + " packets, stop " + std::to_string(c.stop_after_ms) + " ms" +
                     (c.after_media ? " behind media" : ""));
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        const auto start = steady_ns();
        std::atomic<std::int64_t> clock{start};
        auto config = pcm_router_config();
        config.clock = [&clock] { return aa::core::Nanoseconds{clock.load()}; };
        gate->clock = [&clock] { return clock.load(); };
        ConcreteAudioRenderWorker audio{config, gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        std::uint64_t sequence = 0;
        const auto submit = [&](aa::protocol::ChannelRole role, std::int64_t at, std::size_t bytes) {
            ++sequence;
            ASSERT_TRUE(audio.submit({{role, sequence, {at}}, std::vector<std::byte>(bytes, std::byte{2})},
                                     {role, 0, sequence, 7}));
            ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
        };
        if (c.after_media) {
            ASSERT_NO_FATAL_FAILURE(submit(aa::protocol::ChannelRole::media_audio, start, 8192));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        }
        std::int64_t last = start;
        for (std::uint64_t k = 0; k < c.packets; ++k) {
            last = start + static_cast<std::int64_t>(k) * 62'500;
            clock = last;
            ASSERT_NO_FATAL_FAILURE(submit(c.role, last, 2));
        }
        // The worker is idle: nothing of the stream has played.
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        const auto writes = gate->writes;
        clock = last + c.stop_after_ms * 1'000'000;
        audio.invalidate(c.role, 1); // AV_STOP
        EXPECT_TRUE(gate->wait_writes(writes + 1)); // it plays at the stop, not only at shutdown
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_FALSE(audio.failure());
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        const auto &stats = report->stats;
        // All of it (the resampler keeps two output frames of every stream).
        EXPECT_EQ(stats.frames_decoded, (c.after_media ? 2'048U : 0U) + c.packets * 3 - 2) << output;
        EXPECT_EQ(stats.frames_decoded, stats.frames_retained) << output;
        EXPECT_EQ(stats.frames_trimmed, 0U) << output;
        // And it is heard: nothing of it is stamped before the clock it is written at.
        std::optional<std::int64_t> first;
        std::uint64_t audible = 0;
        for (std::size_t piece = writes; piece < gate->pcm.size(); ++piece) {
            const auto &pcm = gate->pcm[piece];
            if (std::all_of(pcm.begin(), pcm.end(), [](std::byte b) { return b == std::byte{0}; })) { continue; }
            if (!first) { first = gate->timestamps[piece].count; }
            EXPECT_GE(gate->timestamps[piece].count, gate->clock_ns[piece]) << piece;
            if (gate->timestamps[piece].count >= gate->clock_ns[piece]) { audible += pcm.size() / 4; }
        }
        EXPECT_EQ(audible, c.packets * 3 - 2) << output;
        ASSERT_TRUE(first) << output;
        // Right away: where media ended if that is still to come, else with the 20 ms of
        // lead a retime gives. Not a depth after the stop.
        EXPECT_LE(*first - clock.load(), 20'000'000) << output;
        if (!c.after_media) { EXPECT_EQ(*first - clock.load(), 20'000'000) << output; }
        EXPECT_EQ(stats.playout_overflows, 0U) << output;
        EXPECT_EQ(output.find("audio_stop_discarded"), std::string::npos) << output;
    }
}

// Bot review of #229 at 4f0bffb, P2: the same stream, stopped so late that some or all
// of it is beyond the emergency bound when it plays. 4f0bffb took it to play 60 ms after
// its receipt, reported no cut and wrote it at stamps long past. `spacing_us`: packets
// that straddle the bound are cut up to the first one inside it.
TEST(WiredReceiver, LosslessDelayedStopCutsWhatIsBeyondTheBoundBySourceReceipt) {
    struct Case {
        aa::protocol::ChannelRole role;
        std::int64_t spacing_us;
        std::int64_t plays_after_ms; // the first packet's receipt
        bool after_media;
        std::uint64_t cut_packets;
    };
    constexpr std::uint64_t kPackets = 20;
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const auto system = aa::protocol::ChannelRole::system_audio;
    for (const Case c : {Case{guidance, 62, 2'120, false, 20}, Case{system, 62, 2'120, false, 20},
                         Case{guidance, 62, 10'000, false, 20}, Case{guidance, 62, 2'120, true, 20},
                         Case{guidance, 62, 10'000, true, 20}, Case{guidance, 3'000, 2'030, false, 10},
                         Case{system, 3'000, 2'030, false, 10}, Case{guidance, 3'000, 2'030, true, 10},
                         Case{guidance, 3'000, 1'990, false, 0}}) {
        SCOPED_TRACE(std::to_string(c.spacing_us) + " us, plays after " + std::to_string(c.plays_after_ms) + " ms" +
                     (c.role == system ? " system" : "") + (c.after_media ? " behind media" : ""));
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        const auto start = steady_ns();
        std::atomic<std::int64_t> clock{start};
        auto config = pcm_router_config();
        std::atomic<std::uint64_t> clock_reads{0};
        config.clock = [&] {
            ++clock_reads;
            return aa::core::Nanoseconds{clock.load()};
        };
        gate->clock = [&clock] { return clock.load(); };
        ConcreteAudioRenderWorker audio{config, gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        std::uint64_t sequence = 0;
        const auto submit = [&](aa::protocol::ChannelRole role, std::int64_t at, std::vector<std::byte> payload) {
            ++sequence;
            ASSERT_TRUE(audio.submit({{role, sequence, {at}}, std::move(payload)}, {role, 0, sequence, 7}));
            ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100}));
        };
        const auto media = aa::protocol::ChannelRole::media_audio;
        if (c.after_media) {
            ASSERT_NO_FATAL_FAILURE(submit(media, start, std::vector<std::byte>(8192)));
            ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        }
        const auto packet_at = [&](std::uint64_t k) {
            return start + static_cast<std::int64_t>(k) * c.spacing_us * 1'000;
        };
        // Packet k is one frame of 1,000 + 100 k: a ramp, which resampling keeps.
        for (std::uint64_t k = 0; k < kPackets; ++k) {
            const auto value = static_cast<std::uint16_t>(1'000 + 100 * k);
            clock = packet_at(k);
            ASSERT_NO_FATAL_FAILURE(submit(c.role, packet_at(k), {std::byte(value & 0xFF), std::byte(value >> 8)}));
        }
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        const auto writes = gate->writes;
        clock = start + (c.plays_after_ms - 20) * 1'000'000; // it plays with 20 ms of lead
        const auto reads = clock_reads.load();
        audio.invalidate(c.role, 1); // AV_STOP
        // The worker is at it (a stream cut whole gives no write to wait for), and what
        // plays (behind silence, after media) is written.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (clock_reads == reads && std::chrono::steady_clock::now() < until) { std::this_thread::yield(); }
        ASSERT_NE(clock_reads, reads);
        if (c.cut_packets != kPackets) {
            std::unique_lock lock(gate->mutex);
            ASSERT_TRUE(gate->cv.wait_for(lock, std::chrono::seconds{2}, [&] {
                return std::any_of(gate->pcm.begin() + static_cast<std::ptrdiff_t>(writes), gate->pcm.end(),
                                   [](const auto &pcm) {
                                       return std::any_of(pcm.begin(), pcm.end(),
                                                          [](std::byte b) { return b != std::byte{0}; });
                                   });
            }));
        }
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_FALSE(audio.failure());
        const auto stopped = gate->writes;
        // What comes next is not disturbed, also when all of it was cut.
        clock += 100'000'000;
        ASSERT_NO_FATAL_FAILURE(submit(media, clock, std::vector<std::byte>(8192, std::byte{1})));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_FALSE(audio.failure());
        ASSERT_TRUE(audio.finish());
        const auto output = capture.release();
        const auto report = audio.final_report();
        ASSERT_TRUE(report);
        const auto &stats = report->stats;
        const std::uint64_t media_frames = c.after_media ? 4'096 : 2'048;
        EXPECT_EQ(stats.frames_decoded, media_frames + kPackets * 3 - 2) << output;
        EXPECT_EQ(stats.frames_decoded, stats.frames_retained + stats.frames_overflowed) << output;
        EXPECT_EQ(stats.frames_trimmed, stats.frames_overflowed) << output;
        EXPECT_EQ(stats.playout_overflows, c.cut_packets == 0 ? 0U : 1U) << output;
        if (c.cut_packets == kPackets) {
            EXPECT_EQ(stats.frames_overflowed, kPackets * 3 - 2) << output;
        } else {
            EXPECT_NEAR(static_cast<double>(stats.frames_overflowed), static_cast<double>(c.cut_packets * 3), 4.0)
                << output;
        }
        std::optional<std::uint64_t> first_packet;
        const double gain = c.role == system ? 0.5 : 1.0;
        for (std::size_t piece = writes; piece < stopped; ++piece) {
            const auto &pcm = gate->pcm[piece];
            for (std::size_t at = 0; at + 4 <= pcm.size(); at += 4) {
                const auto sample = static_cast<std::int16_t>(static_cast<std::uint16_t>(pcm[at]) |
                                                              static_cast<std::uint16_t>(pcm[at + 1]) << 8);
                const auto level = static_cast<double>(sample) / gain;
                if (level < 950.0) { continue; } // silence
                const auto k = static_cast<std::uint64_t>(std::max(0.0, std::round((level - 1'000.0) / 100.0)));
                const auto plays =
                    gate->timestamps[piece].count + static_cast<std::int64_t>(at / 4) * 1'000'000'000 / 48'000;
                if (!first_packet) {
                    first_packet = k;
                    EXPECT_NEAR(static_cast<double>(plays - gate->clock_ns[piece]), 20e6, 0.1e6) << output;
                }
                EXPECT_GE(gate->timestamps[piece].count, gate->clock_ns[piece]) << output;
                // The resampler shifts a frame by under one packet.
                EXPECT_LE(plays - packet_at(k), 2'000'000'000 + c.spacing_us * 1'000) << k;
            }
        }
        EXPECT_EQ(first_packet.has_value(), c.cut_packets != kPackets) << output;
        if (first_packet) {
            EXPECT_NEAR(static_cast<double>(*first_packet), static_cast<double>(c.cut_packets), 1.0) << output;
        }
        std::optional<std::int64_t> next;
        for (std::size_t piece = stopped; piece < gate->pcm.size() && !next; ++piece) {
            if (gate->pcm[piece].front() != std::byte{0}) { next = gate->timestamps[piece].count; }
        }
        ASSERT_TRUE(next) << output;
        EXPECT_NEAR(static_cast<double>(*next - clock.load()), 60e6, 0.1e6) << output;
    }
}

// Bot review of #229 at 4f0bffb, P2: no timeline yet, and the first run's slot has already
// passed when the worker gets to it. 4f0bffb wrote it at its historical slot.
TEST(WiredReceiver, LosslessOverdueFirstPlacementGoesByTheCurrentClock) {
    struct Case {
        std::int64_t late_ms; // after the first chunk's receipt
        std::uint64_t cut_frames;
        bool foreign; // stamps of another clock: placed by them, as ever
    };
    for (const Case c : {Case{0, 0, false}, Case{500, 0, false}, Case{1'900, 0, false}, Case{2'100, 5'760, false},
                         Case{2'100, 0, true}}) {
        SCOPED_TRACE(std::to_string(c.late_ms) + (c.foreign ? " foreign" : ""));
        ReceiverLogScope logging{g_running};
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        const std::int64_t received = 1'000'000'000'000;
        std::int64_t clock = received;
        auto config = pcm_router_config();
        config.clock = [&clock] { return aa::core::Nanoseconds{clock}; };
        gate->clock = [&clock] { return clock; };
        auto opened = aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<GatedRenderSink>(gate));
        ASSERT_TRUE(opened);
        auto &router = opened.value();
        const auto media = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(9'600 * 4, std::byte{1}); // 200 ms
        const std::int64_t spacing = 200'000'000;
        for (std::int64_t k = 0; k < 2; ++k) {
            const auto at = received + k * spacing;
            // A foreign stamp is nowhere near the receiver's own receipt.
            const auto input_at = c.foreign ? at + 1'000'000'000'000 : at;
            if (c.foreign) { clock = input_at; }
            ASSERT_TRUE(router.submit({{media, static_cast<std::uint64_t>(k + 1), {at}}, pcm},
                                      aa::core::Nanoseconds{input_at}));
        }
        if (!c.foreign) { clock = received + c.late_ms * 1'000'000; }
        for (;;) {
            auto step = router.render_step();
            ASSERT_TRUE(step);
            if (!step.value().pending) { break; }
        }
        const auto &stats = router.report().stats;
        EXPECT_EQ(stats.frames_overflowed, c.cut_frames);
        EXPECT_EQ(stats.playout_overflows, c.cut_frames == 0 ? 0U : 1U);
        EXPECT_EQ(stats.frames_retained, 2 * 9'600 - c.cut_frames);
        ASSERT_FALSE(gate->timestamps.empty());
        const bool overdue = c.late_ms != 0 && !c.foreign;
        EXPECT_EQ(gate->timestamps.front().count, overdue ? clock + 20'000'000 : received + 60'000'000);
        if (!c.foreign) { EXPECT_GE(gate->timestamps.front().count, gate->clock_ns.front()); }
        auto next = gate->timestamps.front().count;
        for (std::size_t piece = 0; piece < gate->pcm.size(); ++piece) {
            EXPECT_NEAR(static_cast<double>(gate->timestamps[piece].count), static_cast<double>(next), 2.0) << piece;
            next = gate->timestamps[piece].count
                + static_cast<std::int64_t>(gate->pcm[piece].size() / 4) * 1'000'000'000 / 48'000;
        }
    }
}

// Sol review of #229 at 1549533: no frame is written at a time that has passed, and
// each one plays within the emergency bound of its own receipt or is cut and counted.
// - stop_before_render (P2): the stop drains voice parents that never had a render
//   step, behind media that set the timeline. 1549533 wrote them 2.44 s in the past.
// - after_whole_cut (P2): media after a first stream that was cut whole, the slot long
//   passed. 1549533 took the cut's base for a schedule and wrote it 2.94 s in the past.
// - grouped (P3): packets received together, stopped at the bound. 1549533 kept all of
//   them because the first one was inside it.
TEST(WiredReceiver, LosslessEveryFrameIsHeardOrCutByItsOwnReceipt) {
    enum class Kind : std::uint8_t { stop_before_render, after_whole_cut, grouped };
    struct Case {
        Kind kind;
        std::int64_t late_ms; // the stop (or the media render) after the receipt
        bool all_cut;
    };
    constexpr std::uint64_t kPackets = 20;
    constexpr std::uint64_t kVoiceFrames = kPackets * 3 - 2;
    constexpr std::int64_t kBound = 2'000'000'000;
    for (const Case c : {Case{Kind::stop_before_render, 500, false}, Case{Kind::stop_before_render, 1'900, false},
                         Case{Kind::stop_before_render, 2'500, true}, Case{Kind::after_whole_cut, 1'000, false},
                         Case{Kind::after_whole_cut, 3'000, true}, Case{Kind::grouped, 1'980, false}}) {
        SCOPED_TRACE(std::to_string(static_cast<int>(c.kind)) + ", " + std::to_string(c.late_ms) + " ms");
        ReceiverLogScope logging{g_running};
        auto gate = std::make_shared<RenderGate>();
        gate->release();
        const std::int64_t t0 = 1'000'000'000'000;
        std::int64_t clock = t0;
        auto config = pcm_router_config();
        config.clock = [&clock] { return aa::core::Nanoseconds{clock}; };
        gate->clock = [&clock] { return clock; };
        auto opened = aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<GatedRenderSink>(gate));
        ASSERT_TRUE(opened);
        auto &router = opened.value();
        const auto media = aa::protocol::ChannelRole::media_audio;
        const auto guidance = aa::protocol::ChannelRole::guidance_audio;
        std::uint64_t sequence = 0;
        const auto render = [&] {
            for (int i = 0; i < 10'000; ++i) {
                auto step = router.render_step();
                ASSERT_TRUE(step);
                if (!step.value().pending) { return; }
            }
            FAIL() << "render does not settle";
        };
        // Packet k is one frame of 1,000 + 100 k: a ramp, which resampling keeps.
        std::int64_t voice_at = t0;
        const std::int64_t spacing = c.kind == Kind::grouped ? 0 : 62'000;
        const auto packet_at = [&](std::uint64_t k) { return voice_at + static_cast<std::int64_t>(k) * spacing; };
        const auto submit_voice = [&] {
            for (std::uint64_t k = 0; k < kPackets; ++k) {
                const auto value = static_cast<std::uint16_t>(1'000 + 100 * k);
                clock = packet_at(k);
                ASSERT_TRUE(router.submit({{guidance, ++sequence, {packet_at(k)}},
                                           std::vector<std::byte>{std::byte(value & 0xFF), std::byte(value >> 8)}},
                                          aa::core::Nanoseconds{packet_at(k)}));
            }
        };
        std::int64_t media_at = 0;
        std::uint64_t media_frames = 0;
        std::uint64_t expected_cut = 0;
        if (c.kind == Kind::stop_before_render) {
            // Media sets the timeline; the voice parents get no render step before the stop.
            ASSERT_TRUE(router.submit({{media, ++sequence, {t0}}, std::vector<std::byte>(8192)}, aa::core::Nanoseconds{t0}));
            media_frames += 2'048;
            ASSERT_NO_FATAL_FAILURE(render());
            voice_at = t0 + 200'000'000;
            ASSERT_NO_FATAL_FAILURE(submit_voice());
            clock = voice_at + c.late_ms * 1'000'000;
            (void)router.end_stream(guidance);
            ASSERT_NO_FATAL_FAILURE(render());
            if (c.all_cut) { expected_cut = kVoiceFrames; }
        } else if (c.kind == Kind::after_whole_cut) {
            ASSERT_NO_FATAL_FAILURE(submit_voice());
            clock = voice_at + 2'500'000'000;
            (void)router.end_stream(guidance);
            ASSERT_NO_FATAL_FAILURE(render());
            ASSERT_EQ(router.report().stats.frames_overflowed, kVoiceFrames);
            ASSERT_TRUE(gate->pcm.empty());
            clock += 100'000'000;
            media_at = clock;
            ASSERT_TRUE(router.submit({{media, ++sequence, {media_at}}, std::vector<std::byte>(8192, std::byte{1})},
                                      aa::core::Nanoseconds{media_at}));
            media_frames += 2'048;
            clock = media_at + c.late_ms * 1'000'000;
            ASSERT_NO_FATAL_FAILURE(render());
            expected_cut = kVoiceFrames + (c.all_cut ? 2'048 : 0);
        } else {
            ASSERT_NO_FATAL_FAILURE(submit_voice());
            clock = voice_at + c.late_ms * 1'000'000;
            (void)router.end_stream(guidance);
            ASSERT_NO_FATAL_FAILURE(render());
        }
        const auto &stats = router.report().stats;
        EXPECT_EQ(stats.frames_decoded, media_frames + kVoiceFrames);
        EXPECT_EQ(stats.frames_decoded, stats.frames_retained + stats.frames_overflowed);
        if (c.kind != Kind::grouped) { EXPECT_EQ(stats.frames_overflowed, expected_cut); }
        EXPECT_EQ(stats.playout_overflows == 0, stats.frames_overflowed == 0);
        // Each frame written: not in the past, and within the bound of its own receipt.
        std::uint64_t voice_heard = 0;
        std::uint64_t media_heard = 0;
        for (std::size_t piece = 0; piece < gate->pcm.size(); ++piece) {
            const auto &pcm = gate->pcm[piece];
            const auto stamp = gate->timestamps[piece].count;
            for (std::size_t at = 0; at + 4 <= pcm.size(); at += 4) {
                const auto sample = static_cast<std::int16_t>(static_cast<std::uint16_t>(pcm[at]) |
                                                              static_cast<std::uint16_t>(pcm[at + 1]) << 8);
                if (sample == 0) { continue; }
                const auto plays = stamp + static_cast<std::int64_t>(at / 4) * 1'000'000'000 / 48'000;
                EXPECT_GE(stamp, gate->clock_ns[piece]) << piece;
                if (sample == 257) { // media
                    ++media_heard;
                    EXPECT_LE(plays - media_at, kBound + 21'000) << piece;
                    continue;
                }
                if (sample < 950) { continue; } // the resampler's ramp in from silence
                ++voice_heard;
                const auto k = std::min<std::uint64_t>(
                    kPackets - 1, static_cast<std::uint64_t>(std::max(0.0, std::round((sample - 1'000.0) / 100.0))));
                // The resampler shifts a frame by under one packet.
                EXPECT_LE(plays - packet_at(k), kBound + spacing + 21'000) << "packet " << k;
            }
        }
        if (c.kind == Kind::after_whole_cut) { EXPECT_EQ(media_heard, c.all_cut ? 0U : 2'048U); }
        if (c.kind == Kind::stop_before_render) { EXPECT_NEAR(static_cast<double>(voice_heard), c.all_cut ? 0.0 : 58.0, 2.0); }
        if (c.kind == Kind::grouped) {
            // Received together: only the last packet is still inside the bound when it plays.
            EXPECT_GT(stats.frames_overflowed, kVoiceFrames - 4);
            EXPECT_LT(stats.frames_overflowed, kVoiceFrames);
        }
    }
}

// Sol re-check of #229 at 77d64cf, P2: media after a first stream that was cut whole,
// planned by one step that only skipped the elapsed hole, then a 3 s pause before
// the next step. 77d64cf wrote all 2,048 frames 2.98 s in the past from the stale
// plan; they are 3 s past their receipt by then, so they are cut and counted.
TEST(WiredReceiver, LosslessStalePlanAfterWholeCutIsCutNotWrittenInThePast) {
    constexpr std::uint64_t kVoiceFrames = 58;
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const std::int64_t t0 = 1'000'000'000'000;
    std::int64_t clock = t0;
    auto config = pcm_router_config();
    config.clock = [&clock] { return aa::core::Nanoseconds{clock}; };
    gate->clock = [&clock] { return clock; };
    auto opened = aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<GatedRenderSink>(gate));
    ASSERT_TRUE(opened);
    auto &router = opened.value();
    const auto media = aa::protocol::ChannelRole::media_audio;
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    std::uint64_t sequence = 0;
    const auto render = [&] {
        for (int i = 0; i < 10'000; ++i) {
            auto step = router.render_step();
            ASSERT_TRUE(step);
            if (!step.value().pending) { return; }
        }
        FAIL() << "render does not settle";
    };
    for (std::uint64_t k = 0; k < 20; ++k) {
        clock = t0 + static_cast<std::int64_t>(k) * 62'000;
        ASSERT_TRUE(router.submit({{guidance, ++sequence, {clock}}, std::vector<std::byte>{std::byte{0xE8}, std::byte{0x03}}},
                                  aa::core::Nanoseconds{clock}));
    }
    clock = t0 + 2'500'000'000;
    (void)router.end_stream(guidance);
    ASSERT_NO_FATAL_FAILURE(render());
    ASSERT_EQ(router.report().stats.frames_overflowed, kVoiceFrames);
    ASSERT_TRUE(gate->pcm.empty());
    clock += 100'000'000;
    const auto media_at = clock;
    ASSERT_TRUE(router.submit({{media, ++sequence, {media_at}}, std::vector<std::byte>(8192, std::byte{1})},
                              aa::core::Nanoseconds{media_at}));
    clock = media_at + 1'000'000'000;
    auto first = router.render_step();
    ASSERT_TRUE(first);
    ASSERT_TRUE(first.value().pending); // the elapsed hole was skipped, nothing written
    ASSERT_TRUE(gate->pcm.empty());
    clock += 3'000'000'000;
    ASSERT_NO_FATAL_FAILURE(render());
    const auto &stats = router.report().stats;
    EXPECT_EQ(stats.frames_decoded, kVoiceFrames + 2'048);
    EXPECT_EQ(stats.frames_decoded, stats.frames_retained + stats.frames_overflowed);
    EXPECT_EQ(stats.frames_overflowed, kVoiceFrames + 2'048);
    for (std::size_t piece = 0; piece < gate->pcm.size(); ++piece) {
        EXPECT_GE(gate->timestamps[piece].count, gate->clock_ns[piece]) << piece;
        const auto &pcm = gate->pcm[piece];
        EXPECT_TRUE(std::all_of(pcm.begin(), pcm.end(), [](std::byte b) { return b == std::byte{0}; })) << piece;
    }
}

// Sol re-check of #229 at 77d64cf, P3: 48 kHz mono voice, one frame a packet on the
// 48 kHz clock, stopped at the first receipt + 1,980 ms: with the 20 ms lead each
// frame plays exactly at its own 2 s bound. 77d64cf rounded the receipt slack down
// to frames and cut one of them; 1549533 kept all 20.
TEST(WiredReceiver, LosslessVoiceExactlyAtTheBoundIsKept) {
    constexpr std::uint64_t kPackets = 20;
    constexpr std::int64_t kBound = 2'000'000'000;
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const std::int64_t t0 = 1'000'000'000'000;
    std::int64_t clock = t0;
    auto config = pcm_router_config();
    config.roles[aa::audio::role_index(aa::audio::Role::guidance)].input_format = aa::audio::AudioFormat{48000, 1, 16};
    config.clock = [&clock] { return aa::core::Nanoseconds{clock}; };
    gate->clock = [&clock] { return clock; };
    auto opened = aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<GatedRenderSink>(gate));
    ASSERT_TRUE(opened);
    auto &router = opened.value();
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const auto render = [&] {
        for (int i = 0; i < 10'000; ++i) {
            auto step = router.render_step();
            ASSERT_TRUE(step);
            if (!step.value().pending) { return; }
        }
        FAIL() << "render does not settle";
    };
    const auto packet_at = [&](std::uint64_t k) {
        return t0 + static_cast<std::int64_t>(k * 1'000'000'000 / 48'000);
    };
    for (std::uint64_t k = 0; k < kPackets; ++k) {
        clock = packet_at(k);
        ASSERT_TRUE(router.submit({{guidance, k + 1, {clock}}, std::vector<std::byte>{std::byte{0xE8}, std::byte{0x03}}},
                                  aa::core::Nanoseconds{clock}));
        ASSERT_NO_FATAL_FAILURE(render()); // retires the zero-output parent
    }
    clock = t0 + kBound - 20'000'000;
    (void)router.end_stream(guidance);
    ASSERT_NO_FATAL_FAILURE(render());
    const auto &stats = router.report().stats;
    EXPECT_EQ(stats.frames_decoded, kPackets);
    EXPECT_EQ(stats.frames_overflowed, 0U);
    EXPECT_EQ(stats.frames_retained, kPackets);
    std::uint64_t heard = 0;
    for (std::size_t piece = 0; piece < gate->pcm.size(); ++piece) {
        const auto &pcm = gate->pcm[piece];
        const auto stamp = gate->timestamps[piece].count;
        EXPECT_GE(stamp, gate->clock_ns[piece]) << piece;
        for (std::size_t at = 0; at + 4 <= pcm.size(); at += 4) {
            if (pcm[at] == std::byte{0} && pcm[at + 1] == std::byte{0}) { continue; }
            const auto plays = stamp + static_cast<std::int64_t>(at / 4 * 1'000'000'000 / 48'000);
            EXPECT_LE(plays - packet_at(heard), kBound) << "frame " << heard;
            ++heard;
        }
    }
    EXPECT_EQ(heard, kPackets);
}

// Sol re-check of #229 at 89875dc, P3: the probe above with the stop and the
// receipts of packets 2-20 one nanosecond later. Only the first frame is over
// its bound, by 1 ns: 89875dc rounded that deficit down to no frames and kept
// it. The smallest cut goes by the frame's actual output time: one frame.
TEST(WiredReceiver, LosslessVoiceOneNanosecondOverTheBoundIsCut) {
    constexpr std::uint64_t kPackets = 20;
    constexpr std::int64_t kBound = 2'000'000'000;
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    const std::int64_t t0 = 1'000'000'000'000;
    std::int64_t clock = t0;
    auto config = pcm_router_config();
    config.roles[aa::audio::role_index(aa::audio::Role::guidance)].input_format = aa::audio::AudioFormat{48000, 1, 16};
    config.clock = [&clock] { return aa::core::Nanoseconds{clock}; };
    gate->clock = [&clock] { return clock; };
    auto opened = aa::audio::detail::open_router_with_sink_for_test(config, std::make_unique<GatedRenderSink>(gate));
    ASSERT_TRUE(opened);
    auto &router = opened.value();
    const auto guidance = aa::protocol::ChannelRole::guidance_audio;
    const auto render = [&] {
        for (int i = 0; i < 10'000; ++i) {
            auto step = router.render_step();
            ASSERT_TRUE(step);
            if (!step.value().pending) { return; }
        }
        FAIL() << "render does not settle";
    };
    const auto packet_at = [&](std::uint64_t k) {
        return t0 + static_cast<std::int64_t>(k * 1'000'000'000 / 48'000) + (k == 0 ? 0 : 1);
    };
    for (std::uint64_t k = 0; k < kPackets; ++k) {
        clock = packet_at(k);
        ASSERT_TRUE(router.submit({{guidance, k + 1, {clock}}, std::vector<std::byte>{std::byte{0xE8}, std::byte{0x03}}},
                                  aa::core::Nanoseconds{clock}));
        ASSERT_NO_FATAL_FAILURE(render()); // retires the zero-output parent
    }
    clock = t0 + kBound - 20'000'000 + 1;
    (void)router.end_stream(guidance);
    ASSERT_NO_FATAL_FAILURE(render());
    const auto &stats = router.report().stats;
    EXPECT_EQ(stats.frames_decoded, kPackets);
    EXPECT_EQ(stats.frames_overflowed, 1U);
    EXPECT_EQ(stats.frames_retained, kPackets - 1);
    std::uint64_t heard = 1;
    for (std::size_t piece = 0; piece < gate->pcm.size(); ++piece) {
        const auto &pcm = gate->pcm[piece];
        const auto stamp = gate->timestamps[piece].count;
        EXPECT_GE(stamp, gate->clock_ns[piece]) << piece;
        for (std::size_t at = 0; at + 4 <= pcm.size(); at += 4) {
            if (pcm[at] == std::byte{0} && pcm[at + 1] == std::byte{0}) { continue; }
            const auto plays = stamp + static_cast<std::int64_t>(at / 4 * 1'000'000'000 / 48'000);
            EXPECT_LE(plays - packet_at(heard), kBound) << "frame " << heard;
            ++heard;
        }
    }
    EXPECT_EQ(heard, kPackets);
}

// Third review of #229, P2: an AV_STOP/START storm through the production worker.
// 07b82f0 scheduled the last of 80 one-chunk streams 3.4 s after its receipt.
TEST(WiredReceiver, LosslessStopStartStormStaysWithinTheEmergencyBound) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto media = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(8192, std::byte{1});
    std::int64_t last = 0;
    for (std::uint64_t k = 0; k < 80; ++k) {
        last = steady_ns();
        ASSERT_TRUE(audio.submit({{media, k + 1, {last}}, pcm}, {media, k, 1, 7})) << k;
        ASSERT_TRUE(audio.take_completion(std::chrono::steady_clock::now() + std::chrono::milliseconds{100})) << k;
        audio.invalidate(media, k + 1);
    }
    gate->release();
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
    EXPECT_FALSE(audio.failure());
    ASSERT_TRUE(audio.finish());
    const auto output = capture.release();
    const auto report = audio.final_report();
    ASSERT_TRUE(report);
    ASSERT_FALSE(gate->timestamps.empty()) << output;
    // 2 s after its content time: the start of its chunk at the earliest.
    EXPECT_LE(gate->timestamps.back().count - last, 2'000'000'000 + 2048LL * 1'000'000'000LL / 48000LL);
    EXPECT_GT(report->stats.frames_overflowed, 50'000U) << output;
    EXPECT_EQ(report->stats.frames_decoded, report->stats.frames_retained + report->stats.frames_overflowed) << output;
    EXPECT_NE(output.find("\"event\":\"audio_playout_overflow\""), std::string::npos) << output;
    EXPECT_EQ(output.find("audio_stop_discarded"), std::string::npos) << output;
}

namespace {

// Blocks one write for a while; every other returns at once.
class StallingRenderSink final : public aa::audio::detail::ObservedAudioSink {
  public:
    StallingRenderSink(std::size_t write, std::chrono::milliseconds stall, std::atomic<std::size_t> &writes)
        : stalled_(write), stall_(stall), writes_(writes) {}
    aa::core::Result<void> write(const aa::audio::MixedChunk &) override {
        if (++writes_ == stalled_) { std::this_thread::sleep_for(stall_); }
        return {};
    }
    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    aa::audio::SinkProbeStats probe_stats() const override { return {}; }
    aa::audio::RenderBarrierStats render_stats() const override { return {}; }
  private:
    std::size_t stalled_;
    std::chrono::milliseconds stall_;
    std::atomic<std::size_t> &writes_;
};

} // namespace

// Re-review of #229, P2: through a sink stall the video hold follows the audio
// that is really heard: a frame whose audio sits in a blocked write waits for
// it, and what follows keeps the offset the retimed audio plays with. Production
// worker, outlet, release timer and a real IPC consumer; a video unit arrives
// with every media chunk. 4a3f49f was 241 ms ahead after a 300 ms stall, with
// three pairs over 150 ms.
TEST(WiredReceiver, WiredVideoHoldStaysInSyncThroughASinkStall) {
    constexpr std::int64_t kChunkNs = 2048LL * 1'000'000'000LL / 48000LL;
    constexpr std::size_t kChunks = 40;
    for (const int stall_ms : {0, 300, 600}) {
        SCOPED_TRACE(stall_ms);
        ReceiverLogScope logging{g_running};
        StdoutCaptureGuard capture;
        std::mutex mutex;
        std::vector<aa::audio::WriteCompletion> writes;
        std::atomic<std::size_t> written{0};
        auto config = pcm_router_config();
        config.on_write_completed = [&](const aa::audio::WriteCompletion &value) {
            const std::lock_guard lock(mutex);
            writes.push_back(value);
        };
        ConcreteAudioRenderWorker audio{config, [&](const auto &opened) {
            return aa::audio::detail::open_router_with_sink_for_test(
                opened, std::make_unique<StallingRenderSink>(
                            stall_ms == 0 ? 0 : 9, std::chrono::milliseconds{stall_ms}, written));
        }};
        ASSERT_TRUE(audio.ready());
        VideoOutlet outlet{[](const std::string &) {}};
        std::chrono::milliseconds hold{};
        bool follow = false;
        aa::tools::configure_video_hold(outlet, audio,
                                        {aa::audio::kWiredPlayoutDepth.count / 1'000'000, 0, std::nullopt},
                                        follow, hold);
        ASSERT_TRUE(follow);
        outlet.start_release_timer();
        auto pair = videotest::make_pair({});
        ASSERT_TRUE(pair);
        outlet.install(std::move(pair.value().producer));
        std::vector<std::pair<std::int64_t, std::int64_t>> shown; // timestamp, received
        std::thread consumer{[&] {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{6};
            while (shown.size() < kChunks && std::chrono::steady_clock::now() < until) {
                const auto received = pair.value().consumer.receive(Milliseconds{100});
                if (!received || received.value() != aa::ipc::ReceiveStatus::complete) { continue; }
                shown.emplace_back(static_cast<std::int64_t>(pair.value().consumer.access_unit().timestamp_ns),
                                   steady_ns());
            }
        }};
        const std::vector<std::byte> pcm(8192, std::byte{1});
        const auto start = steady_ns() + 10'000'000;
        bool accepted = true;
        for (std::uint64_t k = 0; k < kChunks; ++k) {
            const auto at = start + static_cast<std::int64_t>(k) * kChunkNs;
            std::this_thread::sleep_for(std::chrono::nanoseconds{at - steady_ns()});
            const auto role = aa::protocol::ChannelRole::media_audio;
            accepted = accepted && audio.submit({{role, k + 1, {at}}, pcm}, {role, 0, k + 1, 7});
            accepted = accepted && outlet.on_message(
                {{aa::protocol::ChannelRole::video, k + 1, {at}}, wiredtest::kVideoIdr});
            (void)audio.take_completion(std::chrono::steady_clock::now());
        }
        consumer.join();
        EXPECT_TRUE(accepted);
        EXPECT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{3}));
        outlet.close();
        ASSERT_TRUE(audio.finish());
        (void)capture.release();
        ASSERT_EQ(shown.size(), kChunks);
        const std::lock_guard lock(mutex);
        // Pair every unit with the chunk of its content time, as the A/V
        // collector does. The chunk is heard at its slot, or when the sink
        // took it if that is later.
        std::size_t over_50 = 0;
        std::int64_t worst = 0;
        std::size_t paired = 0;
        for (const auto &[timestamp, received] : shown) {
            const aa::audio::WriteCompletion *chunk = nullptr;
            for (const auto &write : writes) {
                const auto content = write.scheduled.count - write.playout_offset.count;
                if (std::abs(content - timestamp) < 10'000'000) { chunk = &write; break; }
            }
            ASSERT_NE(chunk, nullptr) << timestamp - start;
            ++paired;
            const auto heard = std::max(chunk->scheduled.count, chunk->completed.count);
            const auto skew = received - heard;
            worst = std::max(worst, std::abs(skew));
            if (std::abs(skew) > 50'000'000) { ++over_50; }
        }
        EXPECT_EQ(paired, kChunks);
        EXPECT_LE(worst, 60'000'000) << worst;
        EXPECT_LE(over_50, 1U); // none but for host scheduling
        EXPECT_EQ(outlet.capped_holds(), 0U);
        if (stall_ms != 0) {
            EXPECT_GT(audio.current_playout_offset(), std::chrono::milliseconds{stall_ms - 60});
            // What the blocked chunk itself was heard with, not its schedule.
            EXPECT_GT(audio.playout_offset_at({start + 8 * kChunkNs + 1'000'000}),
                      std::chrono::milliseconds{stall_ms - 10});
        }
    }
}

// Re-review of #229, P2: 16 chunks 1 ms apart are 682 ms deep. Wired keeps them
// all, so its hold cap is 700 ms (4a3f49f: 400 ms, 282 ms of skew).
TEST(WiredReceiver, WiredVideoHoldFollowsASixteenChunkBurst) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    gate->release();
    ConcreteAudioRenderWorker audio{pcm_router_config(), gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    VideoOutlet outlet{[](const std::string &) {}};
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::seconds{400};
    VideoOutlet::IdrRecoveryHooks hooks;
    hooks.clock = [&] { return now; };
    outlet.set_idr_recovery(std::move(hooks));
    auto pair = videotest::make_pair({});
    ASSERT_TRUE(pair);
    outlet.install(std::move(pair.value().producer));
    std::chrono::milliseconds hold{};
    bool follow = false;
    aa::tools::configure_video_hold(outlet, audio,
                                    {aa::audio::kWiredPlayoutDepth.count / 1'000'000, 0, std::nullopt},
                                    follow, hold);
    ASSERT_TRUE(follow);
    const std::vector<std::byte> pcm(8192, std::byte{1});
    const auto role = aa::protocol::ChannelRole::media_audio;
    const auto arrival = steady_ns();
    for (std::uint64_t seq = 1; seq <= 16; ++seq) {
        ASSERT_TRUE(audio.submit({{role, seq, {arrival + static_cast<std::int64_t>(seq) * 1'000'000}}, pcm},
                                 {role, 0, seq, 7}));
    }
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    // On-cadence chunks let the slewed report reach the full depth.
    std::int64_t content = 0;
    for (std::uint64_t seq = 17; seq <= 60; ++seq) {
        content = arrival + 16'000'000 + static_cast<std::int64_t>(seq - 16) * 42'666'666;
        ASSERT_TRUE(audio.submit({{role, seq, {content}}, pcm}, {role, 0, seq, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        if (audio.playout_offset_at({content}) > std::chrono::milliseconds{660}) { break; }
    }
    ASSERT_GT(audio.playout_offset_at({content}), std::chrono::milliseconds{660});
    ASSERT_LT(audio.playout_offset_at({content}), std::chrono::milliseconds{700});
    ASSERT_TRUE(outlet.on_message({{aa::protocol::ChannelRole::video, 1, {content}}, wiredtest::kVideoIdr}));
    now += std::chrono::milliseconds{640};
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.delayed_units(), 1U); // still held: its audio plays later
    now += std::chrono::milliseconds{60};
    ASSERT_TRUE(outlet.release_held());
    EXPECT_EQ(outlet.delayed_units(), 0U);
    EXPECT_EQ(outlet.capped_holds(), 0U);
    ASSERT_TRUE(audio.finish());
    (void)capture.release();
}

TEST(WiredReceiver, WorkerStartupInflightAndOtherRolePendingNeverAuthorizeIdle) {
    ReceiverLogScope logging{g_running};
    for (const int scenario : {0, 1, 2}) {
        SCOPED_TRACE(scenario);
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        const auto base = steady_ns() - 10'000'000'000LL;
        std::atomic<std::int64_t> now{base + 5'000'000};
        ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), gated_router(gate),
            [&] { return aa::core::Nanoseconds{now.load()}; }};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto voice = aa::protocol::ChannelRole::guidance_audio;
        const std::vector<std::byte> pcm(960, std::byte{1});
        if (scenario == 0) { now.fetch_add(2'400'000'000); }
        ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
        ASSERT_TRUE(gate->wait_writes(1));
        if (scenario == 2) {
            const std::vector<std::byte> voice_pcm(160, std::byte{1});
            ASSERT_TRUE(audio.submit({{voice, 3, {base + 5'000'000}}, voice_pcm}, {voice, 0, 3, 7}));
            audio.invalidate(role, 1);
        } else if (scenario == 1) {
            // Even an empty queue is not settled while its detached write remains.
            audio.invalidate(role, 1);
        }
        now.store(base + 2'405'000'000);
        ASSERT_TRUE(audio.submit({{role, 2, {base + 2'405'000'000}}, pcm},
                                  {role, scenario == 0 ? 0U : 1U, 2, 7}));
        gate->release();
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        ASSERT_TRUE(audio.failure());
        EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::invalid_argument);
        EXPECT_FALSE(audio.finish());
        EXPECT_EQ(audio.final_report()->stats.frames_idle_skipped, 0U);
        const auto output = capture.release();
        EXPECT_EQ(output.find("audio_idle_resume"), std::string::npos) << output;
        EXPECT_EQ(output.find("audio_idle_skipped"), std::string::npos) << output;
    }
}

TEST(WiredReceiver, WorkerPrematureReceiptCannotBecomeIdleDuringDelayedProcessing) {
    ReceiverLogScope logging{g_running};
    StdoutCaptureGuard capture;
    auto gate = std::make_shared<RenderGate>();
    const auto base = steady_ns() - 10'000'000'000LL;
    std::atomic<std::int64_t> now{base + 5'000'000};
    ConcreteAudioRenderWorker *worker = nullptr;
    const auto owner = std::this_thread::get_id();
    bool delay_receipt = false;
    ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), gated_router(gate), [&] {
        const aa::core::Nanoseconds receipt{now.load()};
        if (std::this_thread::get_id() == owner && delay_receipt) {
            // Capture receipt before settlement, then let reconciliation finish
            // before returning it to submit's owner-side processing.
            delay_receipt = false;
            gate->release();
            EXPECT_TRUE(worker->wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
            now.fetch_add(2'400'000'000);
        }
        return receipt;
    }};
    worker = &audio;
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
    ASSERT_TRUE(gate->wait_writes(1));
    delay_receipt = true;
    ASSERT_TRUE(audio.submit({{role, 2, {base + 2'405'000'000}}, pcm}, {role, 0, 2, 7}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.failure());
    EXPECT_EQ(audio.failure()->code(), aa::ErrorCode::invalid_argument);
    EXPECT_FALSE(audio.finish());
    EXPECT_EQ(audio.final_report()->stats.frames_idle_skipped, 0U);
    const auto output = capture.release();
    EXPECT_EQ(output.find("audio_idle_resume"), std::string::npos) << output;
}

TEST(WiredReceiver, WorkerSettledIdleCannotReviveStoppedOrFailedRoute) {
    ReceiverLogScope logging{g_running};
    for (const bool fail : {false, true}) {
        StdoutCaptureGuard capture;
        auto gate = std::make_shared<RenderGate>();
        gate->fail_write = fail;
        gate->release();
        const auto base = steady_ns() - 10'000'000'000LL;
        std::atomic<std::int64_t> now{base + 5'000'000};
        ConcreteAudioRenderWorker audio{pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}), first_open_only(gated_router(gate)),
            [&] { return aa::core::Nanoseconds{now.load()}; }};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const std::vector<std::byte> pcm(960, std::byte{1});
        ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 7}));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        if (!fail) { audio.stop(); }
        now.fetch_add(2'400'000'000);
        audio.invalidate(role, 1);
        const auto rejected = audio.submit({{role, 2, {base + 2'405'000'000}}, pcm}, {role, 1, 2, 7});
        ASSERT_FALSE(rejected);
        EXPECT_EQ(rejected.error().code(), fail ? aa::ErrorCode::audio_sink_unavailable : aa::ErrorCode::cancelled);
        EXPECT_EQ(audio.finish().has_value(), !fail);
        EXPECT_EQ(audio.final_report()->stats.frames_idle_skipped, 0U);
        const auto output = capture.release();
        EXPECT_EQ(output.find("audio_idle_resume"), std::string::npos) << output;
        EXPECT_EQ(output.find("audio_idle_skipped"), std::string::npos) << output;
    }
}

TEST(WiredReceiver, WorkerCapacityChargesReservationsUntilRenderAndRejectsOverflowWithoutCredit) {
    ReceiverLogScope logging{g_running};
    const auto role = aa::protocol::ChannelRole::media_audio;
    const auto voice = aa::protocol::ChannelRole::guidance_audio;
    for (const int scenario : {0, 1, 2}) {
        SCOPED_TRACE(scenario);
        auto gate = std::make_shared<RenderGate>();
        ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const std::vector<std::byte> first(scenario == 0 ? 4U : 19200U, std::byte{1});
        const auto base = steady_ns();
        ASSERT_TRUE(audio.submit({{role, 7, {base}}, first}, {role, 0, 7, 3}));
        ASSERT_TRUE(gate->wait_writes(1));
        const std::vector<std::byte> rest(scenario == 0 ? 4U : scenario == 1 ? 19200U : 6400U,
                                          std::byte{1});
        const int count = scenario == 0 ? 3 : 1;
        std::vector<aa::channels::AvDeliveryId> admitted{{role, 0, 7, 3}};
        for (int i = 0; i < count; ++i) {
            const auto second_role = scenario != 2 ? role : i == 0 ? voice
                : aa::protocol::ChannelRole::system_audio;
            const aa::channels::AvDeliveryId id{second_role, 0,
                                                static_cast<std::uint64_t>(8 + i), 3};
            ASSERT_TRUE(audio.submit({{second_role, id.sequence,
                                      {base + (scenario == 0 ? (i + 1) * 20'834LL
                                                                : 100'000'000LL + i * 50'000'000LL)}}, rest},
                                     id));
            admitted.push_back(id);
        }
        const auto full_role = scenario == 2 ? voice : role;
        const aa::channels::AvDeliveryId overflow_id{full_role, 0, 99, 3};
        const auto rejected = audio.submit({{full_role, 99, {base}}, {rest.data(), 1}}, overflow_id);
        ASSERT_FALSE(rejected);
        EXPECT_EQ(rejected.error().code(), aa::ErrorCode::ipc_queue_full);
        const auto rejection = audio.last_queue_rejection();
        ASSERT_TRUE(rejection);
        EXPECT_EQ(rejection->source, aa::diagnostics::QueueSource::audio_worker);
        EXPECT_EQ(rejection->reason, scenario == 0 ? aa::diagnostics::QueueReason::slots
            : aa::diagnostics::QueueReason::bytes);
        EXPECT_EQ(rejection->items, scenario == 2 ? 1U : admitted.size());
        EXPECT_EQ(rejection->capacity, 4U);
        EXPECT_EQ(rejection->byte_capacity, scenario == 2 ? 6400U : 38400U);
        EXPECT_EQ(rejection->unit_capacity, 38400U);
        EXPECT_EQ(rejection->bytes, scenario == 0 ? 16U : scenario == 1 ? 38400U : 6400U);
        EXPECT_EQ(rejection->units, scenario == 0 ? 16U : 38400U);
        EXPECT_EQ(rejection->requested_bytes, 1U);
        EXPECT_EQ(rejection->requested_units, scenario == 2 ? 12U : 4U);
        const auto charged = audio.rejection_snapshot();
        ASSERT_TRUE(charged);
        ASSERT_TRUE(charged->active);
        EXPECT_EQ(charged->active->delivery, admitted.front());
        EXPECT_FALSE(charged->active->write);
        std::array<std::size_t, 4> expected_counts{};
        for (const auto &id : admitted) {
            ++expected_counts[id.role == role ? 0U : id.role == voice ? 1U : 2U];
        }
        EXPECT_EQ(charged->occupied_by_role, expected_counts);
        const std::size_t credited = scenario == 0 ? 3 : 1;
        EXPECT_EQ(charged->pending_completions_by_role,
                  (std::array<std::size_t, 4>{credited, 0, 0, 0}));
        for (std::size_t i = 0; i < credited; ++i) {
            const auto completion = audio.take_completion(std::chrono::steady_clock::now() +
                                                          std::chrono::seconds{2});
            ASSERT_TRUE(completion);
            EXPECT_EQ(*completion, admitted[i]);
        }
        EXPECT_FALSE(audio.take_completion(std::chrono::steady_clock::now()));
        // Reservations stay charged until render: taking every completion did
        // not free capacity.
        EXPECT_TRUE(audio.outstanding());
        const auto still_full = audio.submit({{full_role, 99, {base}}, {rest.data(), 1}}, overflow_id);
        ASSERT_FALSE(still_full);
        EXPECT_EQ(still_full.error().code(), aa::ErrorCode::ipc_queue_full);
        const auto frozen = audio.rejection_snapshot();
        ASSERT_TRUE(frozen);
        EXPECT_EQ(frozen->pending_completions_by_role, (std::array<std::size_t, 4>{0, 0, 0, 0}));
        gate->release();
        ASSERT_TRUE(gate->wait_writes(static_cast<std::size_t>(count + 1)));
        ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_EQ(audio.rejection_snapshot(), frozen);
        // Every withheld credit is granted exactly once after the renders.
        std::vector<aa::channels::AvDeliveryId> granted;
        while (const auto completion = audio.take_completion()) { granted.push_back(*completion); }
        ASSERT_EQ(granted.size(), admitted.size() - credited);
        for (const auto &id : granted) {
            EXPECT_NE(std::find(admitted.begin() + static_cast<std::ptrdiff_t>(credited),
                                admitted.end(), id), admitted.end());
        }
        const std::int64_t tail_stamp = scenario == 0 ? 4 * 20'834LL
            : scenario == 1 ? 200'000'000LL : 250'000'000LL;
        const std::vector<std::byte> tail_pcm(1600, std::byte{1});
        const auto after_render =
            audio.submit({{full_role, 99, {base + tail_stamp}}, tail_pcm}, overflow_id);
        ASSERT_TRUE(after_render);
        EXPECT_FALSE(audio.last_queue_rejection());
        EXPECT_FALSE(audio.current_rejection_snapshot());
        EXPECT_EQ(audio.rejection_snapshot(), frozen);
        const auto tail = audio.take_completion(std::chrono::steady_clock::now() +
                                                std::chrono::milliseconds{200});
        ASSERT_TRUE(tail);
        EXPECT_EQ(*tail, overflow_id);
        EXPECT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
        EXPECT_FALSE(audio.outstanding());
        EXPECT_TRUE(audio.finish());
        EXPECT_EQ(audio.rejection_snapshot(), frozen);
        EXPECT_FALSE(gate->timed_out);
    }
}

TEST(WiredReceiver, WorkerCopiesQueuedPcmAndHeaderAndDiscardsOnlyStaleRole) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    using aa::protocol::ChannelRole;
    const auto base = steady_ns();
    auto pcm = wiredtest::pcm_unit();
    ASSERT_TRUE(audio.submit({{ChannelRole::media_audio, 19, {base}}, pcm},
                             {ChannelRole::media_audio, 0, 19, -91}));
    ASSERT_TRUE(gate->wait_writes(1));
    const auto original = pcm;
    ASSERT_TRUE(audio.submit({{ChannelRole::media_audio, 20, {base + 20'000'000}}, pcm},
                             {ChannelRole::media_audio, 0, 20, -91}));
    pcm.assign(pcm.size(), std::byte{0});
    pcm.clear();
    pcm.shrink_to_fit();
    audio.invalidate(ChannelRole::guidance_audio, 3);
    {
        std::unique_lock lock(gate->mutex);
        gate->cv.wait_until(lock, std::chrono::steady_clock::now() + std::chrono::milliseconds{40},
                             [] { return false; });
    }
    gate->release();
    auto first = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    auto second = audio.take_completion(std::chrono::steady_clock::now() + std::chrono::seconds{2});
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_EQ(*first, (aa::channels::AvDeliveryId{ChannelRole::media_audio, 0, 19, -91}));
    EXPECT_EQ(*second, (aa::channels::AvDeliveryId{ChannelRole::media_audio, 0, 20, -91}));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    ASSERT_TRUE(audio.finish());
    ASSERT_EQ(gate->pcm.size(), 2U);
    std::vector<std::byte> second_pcm;
    for (std::size_t i = 1; i < gate->pcm.size(); ++i) {
        second_pcm.insert(second_pcm.end(), gate->pcm[i].begin(), gate->pcm[i].end());
    }
    EXPECT_EQ(second_pcm, original);
    EXPECT_EQ(gate->timestamps[1].count, base + 20'000'000);
    ASSERT_TRUE(audio.final_report());
    EXPECT_GE(audio.final_report()->stats.last_path_latency.count, 40'000'000);
}

TEST(WiredReceiver, WorkerInvalidationReleasesUndrainedReservationsWithoutEvictionOfNewGeneration) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(4, std::byte{1});
    const auto base = steady_ns();
    for (std::uint64_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base + static_cast<std::int64_t>(i) * 20'834}}, pcm},
                                 {role, 0, i, 1}));
    }
    ASSERT_TRUE(gate->wait_writes(1));
    // Invalidation releases all parent storage; only the detached step survives.
    audio.invalidate(role, 1);
    EXPECT_FALSE(audio.take_completion(std::chrono::steady_clock::now()));
    for (std::uint64_t i = 4; i < 7; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base + static_cast<std::int64_t>(i) * 20'834}}, pcm},
                                 {role, 1, i, 1}));
    }
    audio.invalidate(role, 1);
    for (std::uint64_t i = 4; i < 7; ++i) {
        const auto credited = audio.take_completion();
        ASSERT_TRUE(credited);
        EXPECT_EQ(*credited, (aa::channels::AvDeliveryId{role, 1, i, 1}));
    }
    EXPECT_FALSE(audio.take_completion(std::chrono::steady_clock::now()));
    gate->release();
    ASSERT_TRUE(gate->wait_writes(4));
    ASSERT_TRUE(audio.wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2}));
    EXPECT_FALSE(audio.take_completion(std::chrono::steady_clock::now()));
    EXPECT_FALSE(audio.outstanding());
    EXPECT_TRUE(audio.finish());
    EXPECT_FALSE(gate->timed_out);
}

TEST(WiredReceiver, WorkerTerminalStopDiscardsQueuedTailAndFinalDrainFailureIsLatchedOnce) {
    ReceiverLogScope logging{g_running};
    for (const bool fail_drain : {false, true}) {
        auto gate = std::make_shared<RenderGate>();
        gate->fail_drain = fail_drain;
        ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
        ASSERT_TRUE(audio.ready());
        const auto role = aa::protocol::ChannelRole::media_audio;
        const auto pcm = wiredtest::pcm_unit();
        const auto base = steady_ns();
        ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 1}));
        ASSERT_TRUE(gate->wait_writes(1));
        ASSERT_TRUE(audio.submit({{role, 2, {base + 20'000'000}}, pcm}, {role, 0, 2, 1}));
        audio.stop();
        EXPECT_FALSE(audio.submit({{role, 3, {base}}, pcm}, {role, 0, 3, 1}));
        gate->release();
        EXPECT_EQ(audio.finish().has_value(), !fail_drain);
        EXPECT_EQ(audio.finish().has_value(), !fail_drain);
        EXPECT_FALSE(audio.take_completion());
        EXPECT_EQ(gate->writes, 1U);
        EXPECT_EQ(gate->drains, 1U);
        EXPECT_EQ(gate->destroyed, 1U);
        EXPECT_FALSE(gate->timed_out);
        EXPECT_TRUE(audio.final_report());
    }
}

TEST(WiredReceiver, WorkerOpenFailureJoinsAndPreservesOriginalError) {
    ReceiverLogScope logging{g_running};
    std::thread::id open_thread;
    const auto owner = std::this_thread::get_id();
    ConcreteAudioRenderWorker audio{pcm_router_config(), [&](const auto &)
        -> aa::core::Result<aa::audio::AudioRouter> {
        open_thread = std::this_thread::get_id();
        return aa::Error{aa::ErrorCode::audio_decode_failed};
    }};
    const auto ready = audio.ready();
    ASSERT_FALSE(ready);
    EXPECT_EQ(ready.error().code(), aa::ErrorCode::audio_decode_failed);
    EXPECT_FALSE(audio.finish());
    EXPECT_FALSE(audio.finish());
    EXPECT_NE(open_thread, owner);
    EXPECT_FALSE(audio.final_report());
}

TEST(WiredReceiver, WorkerTimeoutHonoringAdapterStopsWithoutRenderingQueuedTail) {
    ReceiverLogScope logging{g_running};
    auto gate = std::make_shared<RenderGate>();
    gate->write_timeout = std::chrono::milliseconds{30};
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());
    const auto role = aa::protocol::ChannelRole::media_audio;
    const auto pcm = wiredtest::pcm_unit();
    const auto base = steady_ns();
    ASSERT_TRUE(audio.submit({{role, 1, {base}}, pcm}, {role, 0, 1, 1}));
    ASSERT_TRUE(gate->wait_writes(1));
    for (std::uint64_t i = 2; i <= 4; ++i) {
        ASSERT_TRUE(audio.submit({{role, i, {base + static_cast<std::int64_t>(i) * 20'000'000}}, pcm},
                                 {role, 0, i, 1}));
    }
    const auto started = std::chrono::steady_clock::now();
    audio.stop();
    const auto result = audio.finish();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), aa::ErrorCode::audio_sink_unavailable);
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds{500});
    EXPECT_TRUE(gate->timed_out);
    EXPECT_EQ(gate->writes, 1U);
    EXPECT_EQ(gate->destroyed, 1U);
    EXPECT_FALSE(audio.take_completion());
}

TEST(WiredReceiver, ForgetPhoneWhileWaitingForVideoConsumerCompletesWithoutDeadlock) {
    namespace bus = aa::ipc::dbus_adapter;
    namespace faults = aa::trust::test::faults;
    char directory[] = "/tmp/wired-gate-revoke-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{path};
    ASSERT_TRUE(initial.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    const auto approved = initial.approve(aa::trust::TransportIdentity{identity});
    ASSERT_TRUE(approved.has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_recovers = false;
    runtime_quiet = false;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    g_running.store(true);
    auto state = std::make_shared<AdmissionState>();
    admission_link_state = state;
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
        "--video-socket", (root / "video").string(), "--input-socket", (root / "input").string(),
        "--duration-ms", "8000", "--require-video-consumer"};
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    std::vector<std::thread::id> mutations;
    faults::arm(faults::Fault::none);
    faults::set_observer([&] { mutations.push_back(std::this_thread::get_id()); });
    StdoutCaptureGuard capture;
    int code = -1;
    std::thread::id dispatcher;
    ReceiverRunGuard guard;
    guard.worker = std::thread([&] {
        dispatcher = std::this_thread::get_id();
        code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    });
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{5}, [] { return false; });
        if (!stop.stop_requested()) {
            watchdog_fired.store(true);
            g_running.store(false);
        }
    });
    {
        std::unique_lock lock(state->mutex);
        ASSERT_TRUE(state->cv.wait_for(lock, std::chrono::seconds{3},
                                       [&] { return state->created; }))
            << "LINK_NEVER_CREATED";
    }
    auto client = bus::BusConnection::connect_session();
    aa::core::Result<bus::ParsedMessage> reply{aa::Error{aa::ErrorCode::internal}};
    bool registered = false;
    if (client) {
        const aa::ipc::BusName consumer{"org.custom.AndroidAutoReceiverTest.Consumer"};
        const aa::ipc::BusName service{"org.custom.AndroidAutoReceiver"};
        auto named = client.value().request_name(consumer);
        auto owner = client.value().get_name_owner(service);
        if (named && owner) {
            bus::MessageWriter registration;
            registration.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                .interface_name("org.custom.AndroidAutoReceiver1").member("RegisterConsumer")
                .body_signature("s").put_string(consumer.value);
            auto serial = client.value().send_message(bus::MessageType::method_call, registration);
            if (serial) {
                auto result = client.value().await_reply(serial.value(), owner.value());
                registered = result && result.value().type == bus::MessageType::method_return;
            }
            if (registered) {
                bus::MessageWriter forget;
                forget.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                    .interface_name("org.custom.AndroidAutoReceiver1").member("ForgetPhone")
                    .body_signature("t").put_u64(approved.value().value);
                auto sent = client.value().send_message(bus::MessageType::method_call, forget);
                if (sent) {
                    reply = client.value().await_reply(sent.value(), owner.value());
                }
            }
        }
    }
    if (!registered || !reply) {
        g_running.store(false);
    }
    guard.worker.join();
    watchdog.request_stop();
    watchdog.join();
    const auto output = capture.release();
    faults::set_observer({});
    faults::disarm();
    admission_link_state.reset();
    EXPECT_FALSE(watchdog_fired.load()) << "FORGET_WHILE_GATED_DEADLOCK: " << output;
    EXPECT_TRUE(registered) << output;
    ASSERT_TRUE(reply.has_value()) << output;
    EXPECT_EQ(reply.value().type, bus::MessageType::error_reply);
    bus::Cursor external_error{reply.value().body};
    EXPECT_EQ(external_error.read_string().value(), aa::Error{aa::ErrorCode::helper_unavailable}.message());
    EXPECT_EQ(code, 1) << output;
    EXPECT_EQ(runtime_connects.load(), 1) << output;
    EXPECT_NE(output.find("\"to_state\":\"failed\""), std::string::npos) << output;
    EXPECT_EQ(output.find("\"detail\":\"poll\""), std::string::npos) << output;
    EXPECT_EQ(output.find("\"detail\":\"video_admission\""), std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"active\""), std::string::npos) << output;
    ASSERT_FALSE(mutations.empty()) << "ForgetPhone bypassed the owner queue while gated";
    for (const auto thread : mutations) {
        EXPECT_NE(thread, dispatcher) << "store mutation ran on the D-Bus dispatcher";
    }
    aa::trust::ApprovedPhoneStore persisted{path};
    ASSERT_TRUE(persisted.load().has_value());
    EXPECT_EQ(persisted.lookup(runtime_phone), aa::trust::Decision::unknown);
    std::filesystem::remove_all(root);
}

TEST(WiredReceiver, ForgetPhoneWhileStdoutStalledCompletesShutdownBounded) {
    namespace bus = aa::ipc::dbus_adapter;
    namespace faults = aa::trust::test::faults;
    char directory[] = "/tmp/wired-stalled-revoke-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{path};
    ASSERT_TRUE(initial.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    const auto approved = initial.approve(aa::trust::TransportIdentity{identity});
    ASSERT_TRUE(approved.has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_recovers = false;
    runtime_quiet = false;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    g_running.store(true);
    auto state = std::make_shared<AdmissionState>();
    admission_link_state = state;

    struct PipeGuard {
        int pfd[2]{-1, -1};
        int saved_stdout{-1};
        std::mutex mutex;
        void close_read_and_restore() {
            {
                std::lock_guard lock(mutex);
                if (pfd[0] >= 0) {
                    ::close(pfd[0]);
                    pfd[0] = -1;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
            std::lock_guard lock(mutex);
            if (saved_stdout >= 0) {
                ::dup2(saved_stdout, STDOUT_FILENO);
                ::close(saved_stdout);
                saved_stdout = -1;
            }
        }
        ~PipeGuard() {
            close_read_and_restore();
            if (pfd[1] >= 0) {
                ::close(pfd[1]);
                pfd[1] = -1;
            }
        }
    } pipe_guard;

    ASSERT_EQ(::pipe(pipe_guard.pfd), 0);
    pipe_guard.saved_stdout = ::dup(STDOUT_FILENO);
    ASSERT_GE(pipe_guard.saved_stdout, 0);
    {
        const int flags = ::fcntl(pipe_guard.pfd[1], F_GETFL);
        ASSERT_GE(flags, 0);
        ASSERT_EQ(::fcntl(pipe_guard.pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
        std::vector<char> fill(4096, 'x');
        while (::write(pipe_guard.pfd[1], fill.data(), fill.size()) > 0) {}
        ASSERT_EQ(::fcntl(pipe_guard.pfd[1], F_SETFL, flags), 0);
    }
    ASSERT_EQ(::dup2(pipe_guard.pfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ::close(pipe_guard.pfd[1]);
    pipe_guard.pfd[1] = -1;

    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
        "--video-socket", (root / "video").string(), "--input-socket", (root / "input").string(),
        "--duration-ms", "20000", "--require-video-consumer"};
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) { argv.push_back(arg.data()); }

    faults::arm(faults::Fault::none);
    std::promise<int> receiver_promise;
    auto receiver_future = receiver_promise.get_future();
    ReceiverRunGuard guard;
    guard.worker = std::thread([&] {
        receiver_promise.set_value(wired_receiver_main(static_cast<int>(argv.size()), argv.data()));
    });

    std::atomic<bool> watchdog_armed{false};
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{6}, [] { return false; });
        if (!stop.stop_requested() && watchdog_armed.load()) {
            watchdog_fired.store(true);
            g_running.store(false);
            pipe_guard.close_read_and_restore();
        }
    });

    {
        std::unique_lock lock(state->mutex);
        ASSERT_TRUE(state->cv.wait_for(lock, std::chrono::seconds{3},
                                       [&] { return state->created; }))
            << "LINK_NEVER_CREATED";
    }
    aa::wired_receiver::StdoutLog *log = nullptr;
    const auto log_wait_deadline = LogClock::now() + std::chrono::seconds{2};
    while (LogClock::now() < log_wait_deadline &&
           (log = aa::wired_receiver::active_stdout_log.load()) == nullptr) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    ASSERT_NE(log, nullptr);

    auto client = bus::BusConnection::connect_session();
    aa::core::Result<bus::ParsedMessage> reply{aa::Error{aa::ErrorCode::internal}};
    bool registered = false;
    bool queue_full = false;
    if (client) {
        const aa::ipc::BusName consumer{"org.custom.AndroidAutoReceiverTest.ConsumerStalled"};
        const aa::ipc::BusName service{"org.custom.AndroidAutoReceiver"};
        auto named = client.value().request_name(consumer);
        auto owner = client.value().get_name_owner(service);
        if (named && owner) {
            bus::MessageWriter registration;
            registration.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                .interface_name("org.custom.AndroidAutoReceiver1").member("RegisterConsumer")
                .body_signature("s").put_string(consumer.value);
            auto serial = client.value().send_message(bus::MessageType::method_call, registration);
            if (serial) {
                auto result = client.value().await_reply(serial.value(), owner.value());
                registered = result && result.value().type == bus::MessageType::method_return;
            }
            if (registered) {
                // Fill StdoutLog completely while stdout remains stalled before ForgetPhone arrives.
                for (int round = 0;
                     round < 200 &&
                     log->outstanding().second < aa::wired_receiver::StdoutLog::entry_capacity;
                     ++round) {
                    for (int kind = 0; kind < 32; ++kind) {
                        const auto name = "fill" + std::to_string(kind);
                        for (int i = 0; i < 100; ++i) { (void)log->submit_media(name, "{}"); }
                    }
                }
                queue_full =
                    log->outstanding().second == aa::wired_receiver::StdoutLog::entry_capacity;

                watchdog_armed.store(true);
                bus::MessageWriter forget;
                forget.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                    .interface_name("org.custom.AndroidAutoReceiver1").member("ForgetPhone")
                    .body_signature("t").put_u64(approved.value().value);
                auto sent = client.value().send_message(bus::MessageType::method_call, forget);
                if (sent) {
                    reply = client.value().await_reply(sent.value(), owner.value());
                }
            }
        }
    }
    if (!registered || !reply) {
        g_running.store(false);
    }

    const auto finish_status = receiver_future.wait_for(std::chrono::seconds{6});
    if (finish_status != std::future_status::ready) {
        g_running.store(false);
        pipe_guard.close_read_and_restore();
    }
    watchdog.request_stop();
    watchdog.join();
    guard.worker.join();
    const int code = receiver_future.get();
    pipe_guard.close_read_and_restore();
    faults::disarm();
    admission_link_state.reset();
    g_running.store(true);

    EXPECT_FALSE(watchdog_fired.load()) << "Control failure hung on full stalled stdout";
    EXPECT_TRUE(queue_full);
    EXPECT_TRUE(registered);
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(finish_status, std::future_status::ready)
        << "Wired receiver shutdown hung after control failure with stalled stdout";
    EXPECT_EQ(code, 1);
    aa::trust::ApprovedPhoneStore persisted{path};
    ASSERT_TRUE(persisted.load().has_value());
    EXPECT_EQ(persisted.lookup(runtime_phone), aa::trust::Decision::unknown);
    std::filesystem::remove_all(root);
}
} // namespace

struct SustainedRun {
    bool opened = false;
    std::size_t writes = 0;
    std::size_t late_after_recovery = 0; // writes > 50 ms late once 2 s past the hold
    std::int64_t phone_lag = 0;
    std::int64_t tail_sink_lag = 0;      // max lateness over the final half
    std::size_t slots_missing = 0;       // successful writes without a playback slot
    std::int64_t tail_presented_lag = 0; // max(handoff, slot) - scheduled, final half
    bool presented_logged = false;
    bool held = false;
};

constexpr std::int64_t kSustainChunkNs = 8192LL * 1'000'000'000LL / 192000;

SustainedRun run_sustained(std::size_t chunks, int hold_ms, std::size_t hold_after_writes) { // NOLINT(bugprone-easily-swappable-parameters): chunk count, hold milliseconds, and write index have distinct units
    CadencedPcmSource source;
    source.chunks = chunks;
    CadencedGstObservation observed;
    runtime_send_audio = true;
    runtime_pcm_source = &source;
    runtime_audio_ack_attempts.store(0);
    runtime_sink_request_override = [&](const aa::audio::detail::SinkOpenRequest &request) {
        auto outcome = real_runtime_sink(request);
        observed.opened = outcome.sink != nullptr;
        if (outcome.sink) {
            outcome.sink = std::make_unique<CadencedRealGstSink>(
                std::move(outcome.sink), observed, hold_ms, hold_after_writes);
        }
        return outcome;
    };
    const auto result = run_runtime(false, 4500 + static_cast<int>(chunks) * 43, true);
    runtime_sink_request_override = {};
    runtime_pcm_source = nullptr;
    runtime_send_audio = false;
    SustainedRun run;
    run.opened = observed.opened;
    if (!run.opened) { return run; }
    EXPECT_EQ(result.code, 0) << result.output;
    EXPECT_EQ(result.output.find("\"event\":\"err\""), std::string::npos) << result.output;
    EXPECT_EQ(source.arrivals.size(), chunks);
    EXPECT_EQ(source.acks.size(), chunks);
    for (std::size_t i = 0; i < source.arrivals.size(); ++i) {
        run.phone_lag = std::max(run.phone_lag,
            source.arrivals[i] - static_cast<std::int64_t>(i) * kSustainChunkNs);
    }
    run.writes = observed.returned_at.size();
    run.held = observed.entered;
    const auto settle = observed.released_at + 2'000'000'000;
    for (std::size_t i = 0; i < run.writes; ++i) {
        const auto lag = observed.returned_at[i] - observed.scheduled_at[i];
        if (i >= run.writes / 2) { run.tail_sink_lag = std::max(run.tail_sink_lag, lag); }
        const auto &slot = observed.playback_slot_at[i];
        if (observed.succeeded[i] && !slot) { ++run.slots_missing; }
        if (slot && i >= run.writes / 2) {
            run.tail_presented_lag = std::max(run.tail_presented_lag,
                std::max(*slot, observed.returned_at[i]) - observed.scheduled_at[i]);
        }
        if ((!run.held || observed.write_at[i] > settle) && lag > 50'000'000) { ++run.late_after_recovery; }
    }
    std::cout << "SUSTAINED hold_ms=" << hold_ms << " writes=" << run.writes << " late_after_recovery="
              << run.late_after_recovery << " phone_lag_us=" << run.phone_lag / 1000
              << " tail_sink_lag_us=" << run.tail_sink_lag / 1000
              << " tail_presented_lag_us=" << run.tail_presented_lag / 1000
              << " slots_missing=" << run.slots_missing << '\n';
    // Every write logs the key (#60 review); null would mean a write without a
    // slot, which the collector rejects.
    run.presented_logged = result.output.find("\"presented_ns\":") != std::string::npos
                           && result.output.find("\"presented_ns\":null") == std::string::npos;
    return run;
}

// Issue 60: a real-time phone must not be throttled by the receiver's own
// render granularity. PipeWire cannot sustain 5 ms buffers in real time, so a
// sustained cadence (not 8 chunks) is needed to expose cumulative lateness.
TEST(WiredReceiver, RealGstSustainedCadenceKeepsPhoneAndSinkRealTime) {
    const auto run = run_sustained(60, 0, 0);
    if (!run.opened) { GTEST_SKIP() << "real host GStreamer route unavailable"; }
    // A conforming phone is never held back more than one chunk period.
    EXPECT_LE(run.phone_lag, kSustainChunkNs);
    EXPECT_LE(run.tail_sink_lag, 100'000'000);
    // #60: every acknowledged real write reports when it plays, the receiver
    // logs it for the A/V gate, and playback stays near the schedule.
    EXPECT_EQ(run.slots_missing, 0U);
    EXPECT_TRUE(run.presented_logged);
    EXPECT_LE(run.tail_presented_lag, 100'000'000);
}

// Issue 60 (Jetson perf-1800 v4): one transient downstream stall left a
// 3-pieces-per-parent stream permanently ~150 ms late, because PipeWire costs
// about one graph cycle per buffer while catching up. After a 100 ms real-sink
// stall the stream must return to real time and stay there.
TEST(WiredReceiver, RealGstMidStreamStallRecoversToRealTime) {
    const auto run = run_sustained(300, 100, 100);
    if (!run.opened) { GTEST_SKIP() << "real host GStreamer route unavailable"; }
    ASSERT_TRUE(run.held);
    EXPECT_EQ(run.late_after_recovery, 0U);
    EXPECT_LE(run.tail_sink_lag, 20'000'000);
}

// #60/#80: the receiver routes through pulsesink by default (pipewiresink has
// no rate control on PipeWire 1.0.5 / Ubuntu noble and degrades after ~1.5-2.3 h);
// the flag preserves the requested backend and the production opener refuses
// pipewire at startup without silent fallback.
TEST(WiredReceiver, AudioSinkDefaultsToPulseAndFlagSelectsBackend) {
    EXPECT_EQ(pcm_router_config().backend, aa::audio::SinkBackend::pulse);
    EXPECT_EQ(pcm_router_config(aa::audio::SinkBackend::pipewire).backend,
              aa::audio::SinkBackend::pipewire);
    EXPECT_EQ(pcm_router_config(aa::audio::SinkBackend::automatic).backend,
              aa::audio::SinkBackend::automatic);
    EXPECT_EQ(aa::audio::RouterConfig{}.backend, aa::audio::SinkBackend::automatic);

    aa::audio::SinkReport report;
    report.candidates = {{"pipewiresink", true, true, true, "READY"},
                         {"pulsesink", true, true, true, "READY"}};
    const auto automatic = aa::audio::select_sink_backend(report, aa::audio::SinkBackend::automatic);
    EXPECT_TRUE(automatic.usable);
    EXPECT_EQ(automatic.element, "pulsesink");
}

TEST(WiredReceiver, NativeRefusalReasonIsLoggedForOpenAndReopen) {
    // Synthetic factory results exercise production selection and the actual
    // receiver log formatter without any audio server or physical device.
    aa::audio::SinkReport report;
    report.candidates = {{"pipewiresink", true, true, true, "READY"},
                         {"pulsesink", true, true, true, "READY"}};
    ReceiverLogScope logs{g_running};
    for (const auto backend : {aa::audio::SinkBackend::pipewire,
                               aa::audio::SinkBackend::automatic}) {
        const auto selection = aa::audio::select_sink_backend(report, backend);
        report.requested = backend;
        report.selected_element = selection.element;
        report.usable = selection.usable;
        report.cause = selection.cause;
        capture_receiver_stdout();
        log_sink_selected(report, "open");
        log_sink_selected(report, "reopen");
        const auto output = captured_receiver_stdout();
        EXPECT_NE(output.find("pipewiresink"), std::string::npos);
        EXPECT_NE(output.find("pulsesink"), std::string::npos);
        EXPECT_EQ(output.find("unverified"), std::string::npos);
        EXPECT_NE(output.find("\"origin\":\"open\""), std::string::npos);
        EXPECT_NE(output.find("\"origin\":\"reopen\""), std::string::npos);
        EXPECT_EQ(selection.usable, backend == aa::audio::SinkBackend::automatic);
    }
}

TEST(WiredReceiver, ExplicitPipewireFlagFailsAtStartupWithTypedErrorAndCause) {
    char directory[] = "/tmp/wired-pipewire-refusal-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto store_path = root / "approved.json";
    aa::trust::ApprovedPhoneStore store{store_path};
    ASSERT_TRUE(store.load().has_value());

    struct Guard final {
        const std::filesystem::path &root;
        ~Guard() {
            runtime_sink_request_override = {};
            g_running.store(true);
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } guard{root};

    runtime_sink_request_override = [](const aa::audio::detail::SinkOpenRequest &request) {
        return real_runtime_sink(request);
    };
    runtime_connects.store(0);
    g_running.store(true);

    std::vector<std::string> args{
        "receiver", "--port", "1-2.1", "--no-bus",
        "--store", store_path.string(),
        "--video-socket", (root / "video").string(),
        "--input-socket", (root / "input").string(),
        "--audio-sink", "pipewire"};
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) { argv.push_back(arg.data()); }

    capture_receiver_stdout();
    const int code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    const auto output = captured_receiver_stdout();

    EXPECT_EQ(code, 3) << output;
    EXPECT_EQ(runtime_connects.load(), 0);
    EXPECT_NE(output.find("\"event\":\"audio_sink_selected\",\"origin\":\"open\","
                          "\"requested\":\"pipewire\",\"element\":\"\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("pipewiresink"), std::string::npos) << output;
    EXPECT_NE(output.find("pulsesink"), std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"err\",\"detail\":\"audio_router\","
                          "\"code\":\"audio_sink_unavailable\""),
              std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"audio_write_completed\""), std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"audio_chunks\""), std::string::npos) << output;
}

TEST(WiredReceiver, InvalidOrMissingAudioSinkValueIsUsageError) {
    std::string executable = "receiver", port_flag = "--port", port = "1-2.1";
    std::string sink_flag = "--audio-sink", bad = "alsa";
    char *invalid[]{executable.data(), port_flag.data(), port.data(), sink_flag.data(), bad.data()};
    EXPECT_EQ(receiver_main(5, invalid), 2);
    char *missing[]{executable.data(), port_flag.data(), port.data(), sink_flag.data()};
    EXPECT_EQ(receiver_main(4, missing), 2);
}

TEST(WiredReceiver, InvalidScreenFailsBeforeRuntimeAndNamesField) {
    for (const auto& option : {std::pair{"density", "161"}, std::pair{"height-margin", "720"},
                              std::pair{"theme", "3"}, std::pair{"density", "-1"},
                              std::pair{"unknown", "1"}}) {
        std::vector<std::string> args{"receiver", "--port", "1-2.1",
                                      "--screen-" + std::string{option.first}, option.second};
        std::vector<char*> argv;
        for (auto& arg : args) { argv.push_back(arg.data()); }
        testing::internal::CaptureStderr();
        EXPECT_EQ(receiver_main(static_cast<int>(argv.size()), argv.data()), 2);
        const auto error = testing::internal::GetCapturedStderr();
        EXPECT_NE(error.find(std::string{"invalid screen field: "} + option.first), std::string::npos);
    }
}

TEST(WiredReceiver, ServiceDescriptorsUseConfiguredSingleScreen) {
    aa::config::Screen screen;
    screen.density = 320;
    screen.theme = 1;
    const auto descriptors = service_descriptors(aa::input::CapabilityDescriptor::bench_defaults(), screen);
    const auto& video = std::get<aa::protocol::VideoConfiguration>(descriptors.front().configuration);
    EXPECT_EQ(video.screen, screen);
    EXPECT_EQ(video.profiles.size(), 2u);
}

namespace {
std::string hex_of(const std::string &bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const char raw : bytes) {
        const auto c = static_cast<unsigned char>(raw);
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

std::pair<int, std::string> receiver_stderr(std::vector<std::string> args) {
    args.insert(args.begin(), "receiver");
    args.insert(args.begin() + 1, {"--port", "1-2.1"});
    std::vector<char *> argv;
    for (auto &arg : args) { argv.push_back(arg.data()); }
    testing::internal::CaptureStderr();
    const int code = receiver_main(static_cast<int>(argv.size()), argv.data());
    return {code, testing::internal::GetCapturedStderr()};
}
} // namespace

TEST(WiredReceiver, DefaultDiscoveryVideoEntryMatchesGoldenFromMain) {
    // Golden: the video Service entry (id 99) main's encoder produced for the
    // receiver's descriptors (1280x720 then 800x480, H.264 BP, 30 fps,
    // density 160, nothing else). Generated independently of this branch's
    // encoder with `protoc --encode=aap_protobuf.service.Service` from the
    // field values main's put_configuration sets (src/protocol/aasdk_adapter/
    // MediaConfiguration.cpp at dd013ec: resolution, frame rate, codec, density 160).
    const auto services = service_descriptors(aa::input::CapabilityDescriptor::bench_defaults());
    const auto encoded = aa::protocol::encode(aa::protocol::ServiceDiscoveryResponse{services});
    ASSERT_TRUE(encoded.has_value());
    aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
    ASSERT_TRUE(wire.ParseFromArray(encoded.value().data() + 2,
                                   static_cast<int>(encoded.value().size() - 2)));
    const auto video = std::find_if(wire.channels().begin(), wire.channels().end(),
                                    [](const auto &channel) { return channel.id() == 99; });
    ASSERT_NE(video, wire.channels().end());
    EXPECT_EQ(hex_of(video->SerializeAsString()),
              "08631a18080322090802100228a001500322090801100228a0015003");
}

TEST(WiredReceiver, ExperimentalScreenGeometryNeedsExplicitFlag) {
    struct Case { const char *option, *value, *named; };
    for (const auto &c : {Case{"width-margin", "40", "width-margin"}, Case{"height-margin", "80", "height-margin"},
                          Case{"margins-left", "12", "margins"},
                          Case{"pixel-aspect-ratio-e4", "9000", "pixel-aspect-ratio-e4"}}) {
        const auto [code, error] = receiver_stderr({std::string{"--screen-"} + c.option, c.value});
        EXPECT_EQ(code, 2) << c.option;
        EXPECT_NE(error.find(std::string{"--screen-experimental-geometry: "} + c.named), std::string::npos)
            << c.option << ": " << error;
    }
}

TEST(WiredReceiver, ScreenMustFitEveryOfferedProfileAfterScaling) {
    // Valid in 1280x720 pixels (1275 + 4 < 1280) but 797 + 3 = 800 leaves no
    // width in the scaled 800x480 offer.
    const auto [code, error] = receiver_stderr({"--screen-margins-left", "1275", "--screen-margins-right", "4",
                                                "--screen-experimental-geometry"});
    EXPECT_EQ(code, 2);
    EXPECT_NE(error.find("invalid screen field: margins"), std::string::npos) << error;
}

TEST(WiredReceiver, StartupMarginsMustKeepThePaneFloor) {
    // #335: tiny panes crash the phone. Startup margins, aggregate ones
    // included, meet the same floor as SetContentMargins.
    for (const auto &options : std::vector<std::vector<std::string>>{
             {"--screen-margins-left", "1270"},
             {"--screen-width-margin", "961"},
             {"--screen-height-margin", "200", "--screen-margins-top", "281"},
             {"--screen-margins-left", "484", "--screen-margins-right", "476"}}) {
        auto arguments = options;
        arguments.push_back("--screen-experimental-geometry");
        const auto [code, error] = receiver_stderr(arguments);
        EXPECT_EQ(code, 2) << options[0];
        EXPECT_NE(error.find("screen margins leave too small a pane"), std::string::npos) << error;
    }
}

TEST(WiredReceiver, UsageListsScreenOptions) {
    const auto [code, error] = receiver_stderr({"--bogus"});
    EXPECT_EQ(code, 2);
    for (const auto *text : {"--screen-<field> N", "--screen-experimental-geometry", "real-density",
                              "pixel-aspect-ratio-e4", "decoder-additional-depth", "width-margin",
                              "stable-content-insets", "1280x720 (primary profile)"}) {
        EXPECT_NE(error.find(text), std::string::npos) << text;
    }
}

TEST(WiredReceiver, ScreenDescriptionEventLogsEveryField) {
    aa::config::Screen screen;
    EXPECT_EQ(screen_description_event(screen),
              "{\"event\":\"screen_description\",\"density\":160,\"real_density\":null,"
              "\"pixel_aspect_ratio_e4\":null,\"decoder_additional_depth\":null,\"width_margin\":null,"
              "\"height_margin\":null,\"theme\":null,\"margins\":null,\"content_insets\":null,"
              "\"stable_content_insets\":null}");
    screen.density = 240;
    screen.real_density = 210;
    screen.height_margin = 80;
    screen.content_insets = aa::config::ScreenInsets{1, 2, 3, 4};
    EXPECT_EQ(screen_description_event(screen),
              "{\"event\":\"screen_description\",\"density\":240,\"real_density\":210,"
              "\"pixel_aspect_ratio_e4\":null,\"decoder_additional_depth\":null,\"width_margin\":null,"
              "\"height_margin\":80,\"theme\":null,\"margins\":null,"
              "\"content_insets\":{\"top\":1,\"bottom\":2,\"left\":3,\"right\":4},"
              "\"stable_content_insets\":null}");
}

namespace {
// Runs the real receiver_main loop with a synthetic phone that asks for service
// discovery, and returns the video entries it announced.
struct AnnouncedScreen {
    RuntimeResult run;
    std::vector<aap_protobuf::service::media::sink::message::VideoConfiguration> video;
    std::vector<std::pair<int, int>> touchscreens{};
    std::vector<int> sensors{};
};

AnnouncedScreen announce_with(std::vector<std::string> extra) {
    auto gate = std::make_shared<RenderGate>();
    runtime_send_audio = true;
    runtime_extra_args = std::move(extra);
    runtime_discovery_payloads.clear();
    runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };
    runtime_on_poll = [gate] { gate->release(); };
    gate->release();
    AnnouncedScreen out{run_runtime(false, 300, true), {}};
    runtime_sink_override = {};
    runtime_on_poll = {};
    runtime_send_audio = false;
    runtime_extra_args.clear();
    const std::lock_guard lock(runtime_discovery_mutex);
    if (runtime_discovery_payloads.empty()) { return out; }
    aap_protobuf::service::control::message::ServiceDiscoveryResponse wire;
    const auto &payload = runtime_discovery_payloads.front();
    if (!wire.ParseFromArray(payload.data() + 2, static_cast<int>(payload.size() - 2))) { return out; }
    for (const auto &channel : wire.channels()) {
        for (const auto &touch : channel.input_source_service().touchscreen()) {
            out.touchscreens.emplace_back(touch.width(), touch.height());
        }
        for (const auto &item : channel.sensor_source_service().sensors()) { out.sensors.push_back(item.sensor_type()); }
        if (channel.id() == 99) {
            for (const auto &video : channel.media_sink_service().video_configs()) { out.video.push_back(video); }
        }
    }
    return out;
}
} // namespace

// #431: nothing is locked while driving unless --driving-limits asks for it.
TEST(WiredReceiver, ActualMainTellsThePhoneNothingIsRestrictedUnlessAskedTo) {
    using Touch = std::vector<std::pair<int, int>>;
    const auto standard = announce_with({});
    ASSERT_EQ(standard.run.code, 0) << standard.run.output;
    EXPECT_EQ(standard.touchscreens, (Touch{{1280, 720}}));
    EXPECT_EQ(standard.sensors, (std::vector<int>{10, 13}));
    const auto wide = announce_with({"--video-profiles", "1920x1080@60:h264", "--driving-limits", "off"});
    ASSERT_EQ(wide.run.code, 0) << wide.run.output;
    EXPECT_EQ(wide.touchscreens, (Touch{{1920, 1080}}));
    EXPECT_EQ(wide.sensors, (std::vector<int>{10, 13}));
    const auto limited = announce_with({"--driving-limits", "on"});
    ASSERT_EQ(limited.run.code, 0) << limited.run.output;
    EXPECT_EQ(limited.touchscreens, (Touch{{1280, 720}}));
    EXPECT_EQ(limited.sensors, (std::vector<int>{10}));
    testing::internal::CaptureStderr();
    const auto invalid = announce_with({"--driving-limits", "yes"});
    EXPECT_NE(testing::internal::GetCapturedStderr().find("invalid --driving-limits"), std::string::npos);
    EXPECT_EQ(invalid.run.code, 2);
}

TEST(WiredReceiver, ActualMainAnnouncesNonDefaultScreenToThePhone) {
    const auto announced = announce_with({"--screen-density", "240", "--screen-real-density", "210",
                                          "--screen-theme", "2", "--screen-decoder-additional-depth", "1",
                                          "--screen-content-insets-left", "128",
                                          "--screen-content-insets-top", "60"});
    EXPECT_EQ(announced.run.code, 0) << announced.run.output;
    ASSERT_EQ(announced.video.size(), 2u) << announced.run.output;
    for (const auto &v : announced.video) {
        EXPECT_EQ(v.density(), 240u);
        EXPECT_EQ(v.real_density(), 210u);
        EXPECT_EQ(v.decoder_additional_depth(), 1u);
        EXPECT_EQ(v.ui_config().ui_theme(), aap_protobuf::service::media::shared::message::UI_THEME_DARK);
        EXPECT_FALSE(v.has_width_margin());
    }
    // 1280x720 carries the value as given; 800x480 carries it scaled per axis.
    EXPECT_EQ(announced.video[0].ui_config().content_insets().left(), 128u);
    EXPECT_EQ(announced.video[0].ui_config().content_insets().top(), 60u);
    EXPECT_EQ(announced.video[1].ui_config().content_insets().left(), 80u);
    EXPECT_EQ(announced.video[1].ui_config().content_insets().top(), 40u);
    EXPECT_NE(announced.run.output.find("{\"event\":\"screen_description\",\"density\":240,\"real_density\":210"),
              std::string::npos) << announced.run.output;
    EXPECT_EQ(announced.run.output.find("screen_experimental"), std::string::npos);
}

TEST(WiredReceiver, ActualMainAnnouncesExperimentalMarginsPerProfileAndWarns) {
    const auto announced = announce_with({"--screen-experimental-geometry", "--screen-width-margin", "160",
                                          "--screen-height-margin", "120"});
    EXPECT_EQ(announced.run.code, 0) << announced.run.output;
    ASSERT_EQ(announced.video.size(), 2u) << announced.run.output;
    EXPECT_EQ(announced.video[0].width_margin(), 160u);
    EXPECT_EQ(announced.video[0].height_margin(), 120u);
    EXPECT_EQ(announced.video[1].width_margin(), 100u);
    EXPECT_EQ(announced.video[1].height_margin(), 80u);
    const auto warning = announced.run.output.find("\"event\":\"screen_experimental\"");
    ASSERT_NE(warning, std::string::npos) << announced.run.output;
    EXPECT_NE(announced.run.output.find("width-margin is advertised but the display does not crop", warning),
              std::string::npos);
}

TEST(WiredReceiver, ActualMainOffersExtendedProfilesOnlyWhenExplicitlyConfigured) {
    namespace video = aap_protobuf::service::media::sink::message;
    const auto defaults = announce_with({});
    ASSERT_EQ(defaults.run.code,0) << defaults.run.output;
    ASSERT_EQ(defaults.video.size(),2u);
    EXPECT_EQ(defaults.video[0].codec_resolution(),video::VIDEO_1280x720);
    EXPECT_EQ(defaults.video[1].codec_resolution(),video::VIDEO_800x480);
    EXPECT_EQ(defaults.video[0].frame_rate(),video::VIDEO_FPS_30);
    EXPECT_EQ(defaults.video[1].frame_rate(),video::VIDEO_FPS_30);
    // H.264 at 1440p is dropped and logged (#405); the rest keep their order.
    const auto exact = announce_with({"--video-profiles",
                                      "1920x1080@60:h264,2560x1440@60:h264,1920x1080@30:h264,800x480@30:h264",
                                      "--exact-video-profiles",
                                      "--screen-content-insets-left","192"});
    ASSERT_EQ(exact.run.code,0) << exact.run.output;
    EXPECT_NE(exact.run.output.find(
                  R"({"event":"video_profile_dropped","profile":"2560x1440@60:h264","reason":"h264_resolution_refused"})"),
              std::string::npos) << exact.run.output;
    ASSERT_EQ(exact.video.size(),3u);
    EXPECT_EQ(exact.video[0].codec_resolution(),video::VIDEO_1920x1080);
    EXPECT_EQ(exact.video[0].frame_rate(),video::VIDEO_FPS_60);
    EXPECT_EQ(exact.video[1].codec_resolution(),video::VIDEO_1920x1080);
    EXPECT_EQ(exact.video[1].frame_rate(),video::VIDEO_FPS_30);
    EXPECT_EQ(exact.video[0].ui_config().content_insets().left(),192u);
    EXPECT_EQ(exact.video[1].ui_config().content_insets().left(),192u);
    EXPECT_EQ(exact.video[2].ui_config().content_insets().left(),80u);

    const auto with_fallback = announce_with({"--video-profiles",
                                              "2560x1440@60:h264,1920x1080@60:h264,1920x1080@30:h264,800x480@30:h264"});
    ASSERT_EQ(with_fallback.run.code,0) << with_fallback.run.output;
    ASSERT_EQ(with_fallback.video.size(),4u);
    EXPECT_EQ(with_fallback.video[3].codec_resolution(),video::VIDEO_1280x720);
    EXPECT_EQ(with_fallback.video[3].frame_rate(),video::VIDEO_FPS_30);
    EXPECT_EQ(with_fallback.video[3].video_codec_type(),
              aap_protobuf::service::media::shared::message::MEDIA_CODEC_VIDEO_H264_BP);
}

// #405 review: dropping a refused profile never changes the screen basis.
// A refused first profile with pixel values is refused at startup; a later
// refused entry announces exactly the configured geometry, even at the pane
// floor (a quarter of each stream's width left).
TEST(WiredReceiver, ActualMainNeverChangesTheScreenBasisWhenDroppingProfiles) {
    namespace video = aap_protobuf::service::media::sink::message;
    testing::internal::CaptureStderr();
    const auto refused = announce_with({"--video-profiles","2560x1440@60:h264,1920x1080@60:h264",
                                        "--screen-content-insets-left","1920"});
    const auto error = testing::internal::GetCapturedStderr();
    EXPECT_EQ(refused.run.code,2) << refused.run.output;
    EXPECT_TRUE(refused.video.empty());
    EXPECT_NE(error.find("phones refuse that profile"),std::string::npos) << error;

    const auto floor = announce_with({"--video-profiles","1920x1080@60:h264,2560x1440@60:h264,800x480@30:h264",
                                      "--exact-video-profiles","--screen-content-insets-left","1440"});
    ASSERT_EQ(floor.run.code,0) << floor.run.output;
    ASSERT_EQ(floor.video.size(),2u) << floor.run.output;
    EXPECT_EQ(floor.video[0].codec_resolution(),video::VIDEO_1920x1080);
    EXPECT_EQ(floor.video[0].ui_config().content_insets().left(),1440u);
    EXPECT_EQ(floor.video[1].codec_resolution(),video::VIDEO_800x480);
    EXPECT_EQ(floor.video[1].ui_config().content_insets().left(),600u);
}

// #405: an exact offer of only H.264 1440p would loop with no video on the
// phone; the receiver refuses it at startup instead.
TEST(WiredReceiver, ActualMainRefusesAnExactOfferLeftEmptyByPhoneRefusedProfiles) {
    testing::internal::CaptureStderr();
    const auto result = announce_with({"--video-profiles","2560x1440@60:h264","--exact-video-profiles"});
    const auto error = testing::internal::GetCapturedStderr();
    EXPECT_EQ(result.run.code,2) << result.run.output;
    EXPECT_TRUE(result.video.empty());
    EXPECT_NE(error.find("phones refuse H.264 at 2560x1440"),std::string::npos) << error;
}

TEST(WiredReceiver, HevcAvailabilityIsDeterminedByInstalledElements) {
    testing::internal::CaptureStderr();
    const auto result = announce_with({"--video-profiles","1920x1080@60:h265,1280x720@30:h264"});
    const auto error = testing::internal::GetCapturedStderr();
    const auto report = aa::consumer::DecodeHelper::probe_backends(aa::protocol::VideoCodec::h265);
    if (report.software_path_available && aa::consumer::select_backend(report,aa::consumer::DecodeBackend::software).usable) {
        ASSERT_EQ(result.run.code,0) << error;
        ASSERT_EQ(result.video.size(),2u);
        EXPECT_EQ(result.video[0].video_codec_type(),aap_protobuf::service::media::shared::message::MEDIA_CODEC_VIDEO_H265);
    } else {
        EXPECT_EQ(result.run.code,2);
        EXPECT_TRUE(result.video.empty());
        EXPECT_NE(error.find("h265 not available on this host"),std::string::npos) << error;
        EXPECT_NE(error.find("avdec_h265"),std::string::npos) << error;
    }
}

namespace {
struct DbusIdrOwnerRun {
    int code{-1};
    std::string output;
    std::chrono::steady_clock::duration elapsed{};
    bool was_quiet{false};
    bool registered{false};
    bool projection_started{false};
    bool idr_reply_ok{false};
    bool closed{false};
    bool watchdog_fired{false};
    int focus_sends{0};
    int native_sends{0};
};

DbusIdrOwnerRun run_dbus_idr_owner_loop(std::optional<int> fail_focus_send_index,
                                        std::int64_t duration_ms) {
    namespace bus = aa::ipc::dbus_adapter;
    DbusIdrOwnerRun run;
    char directory[] = "/tmp/wired-idr-owner-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{path};
    if (!initial.load().has_value()) {
        std::filesystem::remove_all(root);
        return run;
    }
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    if (!initial.approve(aa::trust::TransportIdentity{identity}).has_value()) {
        std::filesystem::remove_all(root);
        return run;
    }
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_quiet = true;
    runtime_recovers = false;
    runtime_send_audio = false;
    runtime_send_video = true;
    runtime_fail_video_focus_send = fail_focus_send_index;
    runtime_video_focus_sends.store(0);
    runtime_video_native_sends.store(0);
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    runtime_waiting.store(false);
    runtime_closed.store(false);
    g_running.store(true);

    std::vector<std::string> args{
        "receiver", "--port", "1-2.1", "--store", path.string(),
        "--video-socket", (root / "video").string(),
        "--input-socket", (root / "input").string(),
        "--idr-recovery", "transition",
        "--duration-ms", std::to_string(duration_ms)};
    std::vector<char *> argv;
    argv.reserve(args.size());
    for (auto &arg : args) { argv.push_back(arg.data()); }

    capture_receiver_stdout();
    const auto began = std::chrono::steady_clock::now();
    std::thread receiver([&] {
        run.code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
    });
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{8}, [] { return false; });
        if (!stop.stop_requested()) {
            watchdog_fired.store(true);
            g_running.store(false);
        }
    });

    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!runtime_waiting.load() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    run.was_quiet = runtime_waiting.load();

    auto client = bus::BusConnection::connect_session();
    if (client && run.was_quiet) {
        const aa::ipc::BusName consumer{"org.custom.AndroidAutoReceiverTest.IdrConsumer"};
        const aa::ipc::BusName service{"org.custom.AndroidAutoReceiver"};
        const auto named = client.value().request_name(consumer);
        auto owner = client.value().get_name_owner(service);
        const auto owner_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!owner && std::chrono::steady_clock::now() < owner_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
            owner = client.value().get_name_owner(service);
        }
        if (named && owner) {
            const auto call = [&](const char *member, const std::function<void(bus::MessageWriter &)> &fill = {}) {
                bus::MessageWriter writer;
                writer.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                    .interface_name("org.custom.AndroidAutoReceiver1").member(member);
                if (fill) { fill(writer); }
                auto serial = client.value().send_message(bus::MessageType::method_call, writer);
                if (!serial) { return false; }
                auto reply = client.value().await_reply(serial.value(), owner.value());
                return reply.has_value() && reply.value().type == bus::MessageType::method_return;
            };
            run.registered = call("RegisterConsumer", [&](bus::MessageWriter &w) {
                w.body_signature("s").put_string(consumer.value);
            });
            if (run.registered) {
                run.projection_started = call("StartProjection");
            }
            if (run.projection_started) {
                run.idr_reply_ok = call("RequestIdrRecovery");
            }
        }
    }
    if (!run.idr_reply_ok) {
        g_running.store(false);
    }

    receiver.join();
    run.elapsed = std::chrono::steady_clock::now() - began;
    watchdog.request_stop();
    watchdog.join();
    run.output = captured_receiver_stdout();
    run.closed = runtime_closed.load();
    run.watchdog_fired = watchdog_fired.load();
    run.focus_sends = runtime_video_focus_sends.load();
    run.native_sends = runtime_video_native_sends.load();

    runtime_send_video = false;
    runtime_fail_video_focus_send.reset();
    runtime_quiet = false;
    std::filesystem::remove_all(root);
    return run;
}
} // namespace

TEST(WiredReceiver, DbusIdrPartialFocusRestoreFailureExitsImmediatelyWithoutLaterVideo) {
    // Focus send #1 = AvSinkSetup(projected), #2 = transition native (succeeds),
    // #3 = transition restore projected (fails -> channel_focus_restore_failed).
    const auto run = run_dbus_idr_owner_loop(3, 5000);
    EXPECT_FALSE(run.watchdog_fired) << run.output;
    EXPECT_TRUE(run.was_quiet);
    EXPECT_TRUE(run.registered);
    EXPECT_TRUE(run.projection_started);
    EXPECT_TRUE(run.idr_reply_ok);
    EXPECT_EQ(run.code, 1) << run.output;
    EXPECT_TRUE(run.closed);
    EXPECT_LT(run.elapsed, std::chrono::milliseconds{3000}) << run.output;
    EXPECT_EQ(run.native_sends, 1);
    EXPECT_EQ(run.focus_sends, 3);
    EXPECT_NE(run.output.find("\"event\":\"idr_transition_failed\""), std::string::npos) << run.output;
    EXPECT_NE(run.output.find("\"step\":\"restore_focus\""), std::string::npos) << run.output;
    EXPECT_NE(run.output.find("\"error\":\"channel_focus_restore_failed\""), std::string::npos) << run.output;
    EXPECT_NE(run.output.find("\"to_state\":\"failed\""), std::string::npos) << run.output;
    EXPECT_NE(run.output.find("\"error_code\":406"), std::string::npos) << run.output;
    EXPECT_EQ(run.output.find("\"to_state\":\"reconnecting\""), std::string::npos) << run.output;
}

// #240 review P2-1 / P3-4: a consumer stop ends the standalone wired session
// but keeps the bus and the registration; StartProjection opens a new session.
TEST(WiredReceiver, ConsumerStopEndsSessionAndStartProjectionResumes) {
    namespace bus = aa::ipc::dbus_adapter;
    char directory[] = "/tmp/wired-resume-XXXXXX";
    const std::filesystem::path root{::mkdtemp(directory)};
    const auto path = root / "approved.json";
    aa::trust::ApprovedPhoneStore initial{path};
    ASSERT_TRUE(initial.load().has_value());
    const aa::trust::WiredIdentity identity{
        "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
    ASSERT_TRUE(initial.approve(aa::trust::TransportIdentity{identity}).has_value());
    runtime_phone = aa::app::wired_phone_identity(identity).value();
    runtime_quiet = true;
    runtime_links_every_attempt = true;
    runtime_recovers = false;
    runtime_connects.store(0);
    runtime_ciphers.store(0);
    runtime_waiting.store(false);
    runtime_closed.store(false);
    g_shutdown.store(false);
    g_running.store(true);
    std::vector<std::string> args{"receiver", "--port", "1-2.1", "--store", path.string(),
        "--video-socket", (root / "video").string(), "--input-socket", (root / "input").string(),
        "--duration-ms", "20000"};
    std::vector<char *> argv;
    for (auto &arg : args) { argv.push_back(arg.data()); }

    capture_receiver_stdout();
    int code = -1;
    std::thread receiver([&] { code = wired_receiver_main(static_cast<int>(argv.size()), argv.data()); });
    std::atomic<bool> watchdog_fired{false};
    std::jthread watchdog([&](const std::stop_token &stop) {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds{15}, [] { return false; });
        if (!stop.stop_requested()) {
            watchdog_fired.store(true);
            g_shutdown.store(true);
            g_running.store(false);
        }
    });
    const auto wait_for = [](const std::function<bool()> &done) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{4};
        while (!done() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        return done();
    };

    const bool first_session = wait_for([] { return runtime_waiting.load(); });
    bool registered = false, stopped = false, first_closed = false, listed = false;
    bool owner_kept = false, started = false, second_session = false, second_closed = false;
    bool restarted = false, third_session = false;
    std::string state_after_stop;
    auto client = bus::BusConnection::connect_session();
    if (client && first_session) {
        const aa::ipc::BusName consumer{"org.custom.AndroidAutoReceiverTest.Resume"};
        const aa::ipc::BusName service{"org.custom.AndroidAutoReceiver"};
        (void)client.value().request_name(consumer);
        auto owner = client.value().get_name_owner(service);
        const auto call = [&](const char *member,
                              const std::function<void(bus::MessageWriter &)> &fill = {})
            -> std::optional<bus::ParsedMessage> {
            bus::MessageWriter writer;
            writer.destination(service.value).path("/org/custom/AndroidAutoReceiver")
                .interface_name("org.custom.AndroidAutoReceiver1").member(member);
            if (fill) { fill(writer); }
            auto serial = client.value().send_message(bus::MessageType::method_call, writer);
            if (!serial) { return std::nullopt; }
            auto reply = client.value().await_reply(serial.value(), owner.value());
            if (!reply || reply.value().type != bus::MessageType::method_return) { return std::nullopt; }
            return std::move(reply.value());
        };
        if (owner) {
            registered = call("RegisterConsumer", [&](bus::MessageWriter &w) {
                w.body_signature("s").put_string(consumer.value);
            }).has_value();
        }
        if (registered) {
            runtime_waiting.store(false);
            stopped = call("StopProjection").has_value();
            first_closed = wait_for([] { return runtime_closed.load(); });
            // The bus, the registration and ListPhones survive between sessions.
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            listed = call("ListPhones").has_value();
            const auto renewed = client.value().get_name_owner(service);
            owner_kept = renewed && renewed.value().value == owner.value().value;
            if (auto state = call("GetState")) {
                bus::Cursor cursor{state->body};
                if (auto text = cursor.read_string()) state_after_stop = text.value();
            }
            runtime_closed.store(false);
            started = call("StartProjection").has_value();
            second_session = wait_for([] {
                return runtime_waiting.load() && runtime_connects.load() >= 2;
            });
            // Unregistering a started projection ends the session too (P3-4).
            runtime_waiting.store(false);
            (void)call("UnregisterConsumer");
            second_closed = wait_for([] { return runtime_closed.load(); });
            runtime_closed.store(false);
            restarted = call("RegisterConsumer", [&](bus::MessageWriter &w) {
                w.body_signature("s").put_string(consumer.value);
            }).has_value() && call("StartProjection").has_value();
            third_session = wait_for([] {
                return runtime_waiting.load() && runtime_connects.load() >= 3;
            });
        }
    }
    g_shutdown.store(true);
    g_running.store(false);
    receiver.join();
    watchdog.request_stop();
    watchdog.join();
    const auto output = captured_receiver_stdout();
    runtime_links_every_attempt = false;
    runtime_quiet = false;
    g_shutdown.store(false);
    std::filesystem::remove_all(root);

    EXPECT_FALSE(watchdog_fired.load()) << output;
    EXPECT_TRUE(first_session) << output;
    EXPECT_TRUE(registered);
    EXPECT_TRUE(stopped) << output;
    EXPECT_TRUE(first_closed) << output;
    EXPECT_TRUE(listed) << output;
    EXPECT_TRUE(owner_kept);
    EXPECT_EQ(state_after_stop, "stopped");
    EXPECT_TRUE(started) << output;
    EXPECT_TRUE(second_session) << output;
    EXPECT_TRUE(second_closed) << output;
    EXPECT_TRUE(restarted) << output;
    EXPECT_TRUE(third_session) << output;
    EXPECT_EQ(runtime_connects.load(), 3);
    EXPECT_EQ(code, 0) << output;
    EXPECT_NE(output.find("\"state\":\"waiting_for_start\""), std::string::npos) << output;
}

TEST(WiredReceiver, DbusIdrFirstSendFailureKeepsSessionActiveWithoutTeardown) {
    // Focus send #1 = AvSinkSetup(projected), #2 = transition native (fails).
    // First-send failure must keep the session alive until normal duration shutdown.
    const auto run = run_dbus_idr_owner_loop(2, 700);
    EXPECT_FALSE(run.watchdog_fired) << run.output;
    EXPECT_TRUE(run.was_quiet);
    EXPECT_TRUE(run.registered);
    EXPECT_TRUE(run.projection_started);
    EXPECT_TRUE(run.idr_reply_ok);
    EXPECT_EQ(run.code, 0) << run.output;
    EXPECT_EQ(run.native_sends, 0);
    EXPECT_EQ(run.focus_sends, 2);
    EXPECT_EQ(run.output.find("\"event\":\"idr_transition_failed\""), std::string::npos) << run.output;
    EXPECT_EQ(run.output.find("\"to_state\":\"failed\""), std::string::npos) << run.output;
    EXPECT_EQ(run.output.find("channel_focus_restore_failed"), std::string::npos) << run.output;
}

namespace {
std::uint64_t sum_runtime_dropped(const std::string &text) {
    std::uint64_t total = 0;
    const std::string key = "\"backpressure\":";
    for (auto at = text.find("runtime_log_dropped"); at != std::string::npos;
         at = text.find("runtime_log_dropped", at + 1)) {
        const auto value = text.find(key, at);
        if (value != std::string::npos) {
            total += std::stoull(text.substr(value + key.size()));
        }
    }
    return total;
}

struct ActiveStdoutLogBinding final {
    explicit ActiveStdoutLogBinding(aa::wired_receiver::StdoutLog &log) {
        previous = aa::wired_receiver::active_stdout_log.exchange(&log);
    }
    ~ActiveStdoutLogBinding() { aa::wired_receiver::active_stdout_log.store(previous); }
    ActiveStdoutLogBinding(const ActiveStdoutLogBinding &) = delete;
    ActiveStdoutLogBinding &operator=(const ActiveStdoutLogBinding &) = delete;
    aa::wired_receiver::StdoutLog *previous{nullptr};
};
} // namespace

TEST(WiredReceiver, RuntimeDiagnosticsAndAudioReopenKeepTimingOnStalledStdout) {
    // Given: the receiver's stdout log is blocked in ::write and completely full.
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() {
            p.release();
            LogWriteProbe::active = nullptr;
        }
    } probe_guard{probe};

    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write};
    ActiveStdoutLogBinding binding{log};
    fill_log_queue(log);

    // When: steady-state diagnostics emit while stdout is blocked and full.
    StdoutDiagnostics diag;
    auto diag_future = std::async(std::launch::async, [&] {
        const auto t0 = LogClock::now();
        diag.emit_json("{\"kind\":\"stall_diag_probe\"}");
        return LogClock::now() - t0;
    });
    if (diag_future.wait_for(std::chrono::milliseconds{400}) != std::future_status::ready) {
        probe.release();
        FAIL() << "STDIO_DIAGNOSTICS_BLOCKED_ON_FULL_STALLED_STDOUT";
    }
    const auto diag_elapsed = diag_future.get();
    EXPECT_LT(diag_elapsed, std::chrono::milliseconds{50});

    // When: audio sink reopen provenance is logged while stdout is blocked and full.
    const aa::audio::SinkReport reopen_report{aa::audio::SinkBackend::pulse, {}, "pulsesink", true, {}};
    auto reopen_log_future = std::async(std::launch::async, [&] {
        const auto t0 = LogClock::now();
        log_sink_selected(reopen_report, "reopen");
        return LogClock::now() - t0;
    });
    if (reopen_log_future.wait_for(std::chrono::milliseconds{400}) != std::future_status::ready) {
        probe.release();
        FAIL() << "AUDIO_REOPEN_LOG_BLOCKED_ON_FULL_STALLED_STDOUT";
    }
    EXPECT_LT(reopen_log_future.get(), std::chrono::milliseconds{50});

    // When: ConcreteAudioRenderWorker encounters a sink write error (triggering
    // audio_stall_bypass + reopen + publish_bypass_logs + log_sink_selected("reopen"))
    // while stdout is blocked and full, each audio submission still returns
    // within the 200 ms audio-latency gate, and the recovery completes without
    // waiting on stdout. The 1500 ms idle bound only detects a worker blocked
    // on the stalled sink; it is not a latency claim (#90 review 5).
    auto gate = std::make_shared<RenderGate>();
    gate->first_write_delay = std::chrono::milliseconds{0};
    gate->fail_first_write = true;
    ConcreteAudioRenderWorker audio{
        pcm_router_config(aa::audio::SinkBackend::pulse, aa::core::Nanoseconds{0}),
        gated_router(gate)};
    ASSERT_TRUE(audio.ready());

    const auto role = aa::protocol::ChannelRole::media_audio;
    const std::vector<std::byte> pcm(960, std::byte{1});
    const auto t_submit1 = LogClock::now();
    ASSERT_TRUE(audio.submit({{role, 1, {1'000'000'000}}, pcm}, {role, 0, 1, 9}));
    EXPECT_LT(LogClock::now() - t_submit1, std::chrono::milliseconds{200});
    ASSERT_TRUE(gate->wait_writes(1));
    gate->release();

    // Wait for worker reopen + bypass log publication while stdout stays blocked.
    const auto idle_ok = audio.wait_idle(LogClock::now() + std::chrono::milliseconds{1500});
    if (!idle_ok) {
        probe.release();
        FAIL() << "AUDIO_WORKER_BLOCKED_ON_STALLED_STDOUT_DURING_REOPEN";
    }
    const auto t_submit2 = LogClock::now();
    ASSERT_TRUE(audio.submit({{role, 2, {1'005'000'000}}, pcm}, {role, 0, 2, 9}));
    EXPECT_LT(LogClock::now() - t_submit2, std::chrono::milliseconds{200});
    ASSERT_TRUE(gate->wait_writes(2));
    ASSERT_TRUE(audio.wait_idle(LogClock::now() + std::chrono::milliseconds{1500}));
    EXPECT_TRUE(audio.finish());

    // Then: all five lossless records were parked while stdout stayed stalled,
    // and unblocking stdout drains them cleanly, in order, with no errors (#174).
    EXPECT_EQ(log.pending_lossless(), 5U);
    probe.release();
    EXPECT_FALSE(log.finish());
    EXPECT_TRUE(running.load());
    // Nothing here is droppable (#156 + #163 merge): both reopen provenance
    // lines, the non-periodic diag and the collector-visible audio_stall_bypass
    // transitions are parked in pending_lossless and delivered, in order.
    EXPECT_EQ(sum_runtime_dropped(probe.bytes), 0U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"audio_sink_selected\",\"origin\":\"reopen\""), 2U);
    EXPECT_EQ(count_substr(probe.bytes, "{\"event\":\"diag\",\"kind\":\"stall_diag_probe\",\"emit_ns\":"), 1U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"audio_stall_bypass\",\"phase\":\"begin\""), 1U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"audio_stall_bypass\",\"phase\":\"end\""), 1U);
    const auto diag_at = probe.bytes.find("{\"event\":\"diag\",\"kind\":\"stall_diag_probe\",\"emit_ns\":");
    const auto reopen1_at = probe.bytes.find("\"event\":\"audio_sink_selected\",\"origin\":\"reopen\"");
    const auto reopen2_at = probe.bytes.find("\"event\":\"audio_sink_selected\",\"origin\":\"reopen\"", reopen1_at + 1);
    const auto bypass_begin_at = probe.bytes.find("\"event\":\"audio_stall_bypass\",\"phase\":\"begin\"");
    const auto bypass_end_at = probe.bytes.find("\"event\":\"audio_stall_bypass\",\"phase\":\"end\"");
    ASSERT_NE(diag_at, std::string::npos);
    ASSERT_NE(reopen1_at, std::string::npos);
    ASSERT_NE(reopen2_at, std::string::npos);
    ASSERT_NE(bypass_begin_at, std::string::npos);
    ASSERT_NE(bypass_end_at, std::string::npos);
    EXPECT_LT(diag_at, reopen1_at);
    EXPECT_LT(reopen1_at, bypass_begin_at);
    EXPECT_LT(bypass_begin_at, reopen2_at);
    EXPECT_LT(reopen2_at, bypass_end_at);
}

TEST(WiredReceiver, WiredReceiverEndToEndKeepsAvAudioAndControlTimingDuringStdoutStall) {
    if (!std::getenv("AA_STALLED_STDOUT_E2E_CHILD")) {
        std::string executable = "/proc/self/exe";
        std::string filter =
            "--gtest_filter=WiredReceiver.WiredReceiverEndToEndKeepsAvAudioAndControlTimingDuringStdoutStall";
        std::string color = "--gtest_color=no";
        char *args[]{executable.data(), filter.data(), color.data(), nullptr};
        std::string marker_env = "AA_STALLED_STDOUT_E2E_CHILD=1";
        std::vector<char *> environment;
        for (char **entry = ::environ; *entry; ++entry) {
            environment.push_back(*entry);
        }
        environment.push_back(marker_env.data());
        environment.push_back(nullptr);
        pid_t isolated = -1;
        ASSERT_EQ(::posix_spawn(&isolated, executable.c_str(), nullptr, nullptr,
                               args, environment.data()), 0);
        int exited = static_cast<int>(::syscall(SYS_pidfd_open, isolated, 0));
        const bool normal = exited >= 0 && log_readable(exited, std::chrono::seconds{20});
        if (!normal) {
            (void)::kill(isolated, SIGKILL);
        }
        LogChild::close_fd(exited);
        int status = -1;
        pid_t waited;
        do {
            waited = ::waitpid(isolated, &status, 0);
        } while (waited < 0 && errno == EINTR);
        ASSERT_EQ(waited, isolated);
        EXPECT_TRUE(normal);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
        return;
    }

    ASSERT_EQ(std::distance(std::filesystem::directory_iterator{"/proc/self/task"},
                            std::filesystem::directory_iterator{}), 1);

    LogChild child;
    ASSERT_EQ(::pipe2(child.output, O_CLOEXEC), 0);
    ASSERT_EQ(::pipe2(child.control, O_CLOEXEC), 0);
    const int flags = ::fcntl(child.output[1], F_GETFL);
    ASSERT_GE(flags, 0);
    ASSERT_EQ(::fcntl(child.output[1], F_SETFL, flags | O_NONBLOCK), 0);
    const std::string filler(4096, 'F');
    std::size_t filled = 0;
    for (;;) {
        const auto count = ::write(child.output[1], filler.data(), filler.size());
        if (count > 0) {
            filled += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        ASSERT_EQ(count, -1);
        ASSERT_EQ(errno, EAGAIN);
        break;
    }
    ASSERT_GT(filled, 0U);
    ASSERT_EQ(::fcntl(child.output[1], F_SETFL, flags & ~O_NONBLOCK), 0);
    ASSERT_EQ(std::fflush(nullptr), 0);

    child.pid = ::fork();
    ASSERT_GE(child.pid, 0);
    if (child.pid == 0) {
        ::close(child.output[0]);
        ::close(child.control[0]);
        if (::dup2(child.output[1], STDOUT_FILENO) < 0) {
            ::_exit(90);
        }
        ::close(child.output[1]);

        char directory[] = "/tmp/a90-e2e-XXXXXX";
        const char *created_dir = ::mkdtemp(directory);
        if (!created_dir) {
            ::_exit(91);
        }
        const std::filesystem::path root{created_dir};
        const auto store_path = root / "approved.json";
        aa::trust::ApprovedPhoneStore store{store_path};
        const aa::trust::WiredIdentity identity{
            "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
        if (!store.load().has_value() ||
            !store.approve(aa::trust::TransportIdentity{identity}).has_value()) {
            std::filesystem::remove_all(root);
            ::_exit(92);
        }

        runtime_phone = aa::app::wired_phone_identity(identity).value();
        runtime_recovers = false;
        runtime_quiet = false;
        runtime_send_audio = false;
        runtime_send_video = false;
        runtime_connects.store(0);
        runtime_ciphers.store(0);
        runtime_sends.store(0);
        g_running.store(true);

        auto gate = std::make_shared<RenderGate>();
        gate->first_write_delay = std::chrono::milliseconds{0};
        gate->released = true;
        runtime_sink_override = [gate] { return std::make_unique<GatedRenderSink>(gate); };

        auto state = std::make_shared<AdmissionState>();
        admission_link_state = state;

        const auto video_socket = root / "video";
        const auto input_socket = root / "input";
        std::vector<std::string> args{
            "receiver", "--port", "1-2.1", "--no-bus",
            "--store", store_path.string(),
            "--video-socket", video_socket.string(),
            "--input-socket", input_socket.string(),
            "--duration-ms", "15000"};
        std::vector<char *> argv;
        argv.reserve(args.size());
        for (auto &arg : args) {
            argv.push_back(arg.data());
        }

        int receiver_code = -1;
        std::thread receiver([&] {
            receiver_code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
        });

        auto fail_child = [&](int exit_code) -> void {
            g_running.store(false);
            {
                std::lock_guard lock(state->mutex);
                state->closed = true;
                state->cv.notify_all();
            }
            if (receiver.joinable()) {
                receiver.join();
            }
            admission_link_state.reset();
            runtime_sink_override = {};
            std::filesystem::remove_all(root);
            ::_exit(exit_code);
        };

        // fail_child() re-locks state->mutex: decide under the lock, fail after it.
        bool created = false;
        {
            std::unique_lock lock(state->mutex);
            created = state->cv.wait_for(lock, std::chrono::seconds{3},
                                         [&] { return state->created; });
        }
        if (!created) {
            fail_child(93);
        }

        auto cipher = active_test_cipher();
        const auto push_plain = [&](const std::vector<std::byte> &frame) {
            std::lock_guard lock(state->mutex);
            state->inbound.push_back(frame);
            state->cv.notify_all();
        };
        const auto push_channel = [&](std::uint8_t channel, std::vector<std::byte> payload) {
            auto frames = aa::transport::encode_message(
                {channel, aa::transport::MessageKind::specific, std::move(payload)},
                aa::transport::Encryption::encrypted, cipher.get());
            if (!frames.has_value()) {
                fail_child(94);
            }
            std::lock_guard lock(state->mutex);
            for (auto &frame : frames.value()) {
                state->inbound.push_back(std::move(frame));
            }
            state->cv.notify_all();
        };

        const auto video_sock_deadline = LogClock::now() + std::chrono::seconds{3};
        while ((!std::filesystem::exists(video_socket) || !std::filesystem::exists(input_socket)) &&
               LogClock::now() < video_sock_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        auto consumer = aa::ipc::connect_video_consumer(
            aa::ipc::VideoSocketPath{video_socket.string()},
            aa::ipc::VideoClientOptions{{}, aa::ipc::current_uid(), Milliseconds{3000}});
        if (!consumer.has_value()) {
            fail_child(95);
        }

        aa::ipc::InputSender input_sender;
        input_sender.attach(aa::ipc::InputSocketPath{input_socket.string()}, aa::ipc::current_uid());

        // Negotiate up to discovery only. Any frame after the version request
        // comes from the poll loop, so the lossless startup records (through
        // `ready`) are already queued and nothing below waits for stdout.
        namespace p = aa::protocol;
        push_plain(wiredtest::control_frame(
            p::encode(p::VersionResponse{1, 6, 0}).value()));
        push_plain(wiredtest::control_frame(
            p::encode(p::EncapsulatedSsl{{std::byte{1}}}).value()));
        push_plain(wiredtest::discovery_request_frame());
        bool polling = false;
        {
            std::unique_lock lock(state->mutex);
            polling = state->cv.wait_for(lock, std::chrono::seconds{3},
                                         [&] { return state->sent.size() >= 2; });
        }
        if (!polling) {
            fail_child(108);
        }

        // Saturate the StdoutLog queue behind the blocked full stdout pipe
        // BEFORE activation (#90 review P1): the one-shot `active` transition
        // must still reach stdout once the parent drains it.
        auto *active_log = aa::wired_receiver::active_stdout_log.load();
        if (!active_log) {
            fail_child(98);
        }
        while (active_log->outstanding().second < aa::wired_receiver::StdoutLog::entry_capacity) {
            if (active_log->submit("fill")) {
                fail_child(99);
            }
        }

        // Bring session to active with video (99), audio (100), and input (104) open.
        push_plain(wiredtest::open_request_frame(99));
        push_plain(wiredtest::open_request_frame(100));
        push_plain(wiredtest::open_request_frame(104));
        push_channel(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
        push_channel(99, p::encode(p::AvSinkStart{-7, 0}).value());
        const std::vector<std::byte> config_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                                 std::byte{0x01}, std::byte{0x67}, std::byte{0x42}};
        std::vector<std::byte> config_message{std::byte{0x00}, std::byte{0x01}};
        config_message.insert(config_message.end(), config_body.begin(), config_body.end());
        push_channel(99, config_message);
        const std::vector<std::byte> idr_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                              std::byte{0x01}, std::byte{0x65}, std::byte{0x88}};
        push_channel(99, av_data_message(0x1111, idr_body));
        push_channel(100, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value());
        push_channel(100, p::encode(p::AvSinkStart{-17, 0}).value());

        const auto initial_unit = consumer.value().receive(Milliseconds{3000});
        if (!initial_unit.has_value() || initial_unit.value() != aa::ipc::ReceiveStatus::complete) {
            fail_child(96);
        }

        // Warm up InputSender connection before filling the log queue.
        if (!input_sender.send(aa::ipc::InputEvent{aa::ipc::KeyEvent{66, true}}).has_value()) {
            fail_child(97);
        }
        bool input_warmed = false;
        const auto warmup_deadline = LogClock::now() + std::chrono::seconds{2};
        while (LogClock::now() < warmup_deadline) {
            {
                std::lock_guard lock(state->mutex);
                if (std::any_of(state->sent.begin(), state->sent.end(), [](const auto &raw) {
                        const auto f = aa::transport::decode_frame(raw);
                        return f.has_value() && f.value().header.channel == 104;
                    })) {
                    input_warmed = true;
                    break;
                }
            }
            push_plain(wiredtest::encrypted_control_frame(
                p::encode(p::PingRequest{1, {}}).value()));
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        if (!input_warmed) {
            fail_child(97);
        }

        // The queue is still full: the stdout sink has not drained a byte.
        if (active_log->outstanding().second < aa::wired_receiver::StdoutLog::entry_capacity) {
            fail_child(109);
        }

        const auto count_sent_on_channel = [&](std::uint8_t channel) {
            std::lock_guard lock(state->mutex);
            return static_cast<std::size_t>(std::count_if(
                state->sent.begin(), state->sent.end(), [channel](const auto &raw) {
                    const auto f = aa::transport::decode_frame(raw);
                    return f.has_value() && f.value().header.channel == channel;
                }));
        };

        // 1. Input forwarding (< 50 ms) and video while stdout is blocked & full.
        // Video leaves after the default hold (#228, kWiredPlayoutDepth), never
        // before it and less than 50 ms after it.
        const std::size_t input_sent_before = count_sent_on_channel(104);
        const std::vector<std::byte> p_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                            std::byte{0x01}, std::byte{0x41}, std::byte{0x10}};
        // Post-stall units carry payload markers distinct from the warm-up IDR.
        const std::vector<std::byte> post_idr_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                                   std::byte{0x01}, std::byte{0x65}, std::byte{0x44}};
        const std::vector<std::byte> post_p_body{std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                                 std::byte{0x01}, std::byte{0x41}, std::byte{0x55}};
        const auto as_bytes = [](const std::vector<std::byte> &body) {
            std::vector<std::uint8_t> out;
            for (const auto byte : body) {
                out.push_back(std::to_integer<std::uint8_t>(byte));
            }
            return out;
        };
        const auto ends_with = [](const std::vector<std::uint8_t> &payload,
                                  const std::vector<std::uint8_t> &tail) {
            return payload.size() >= tail.size() &&
                std::equal(tail.begin(), tail.end(), payload.end() - static_cast<std::ptrdiff_t>(tail.size()));
        };
        const std::uint64_t warm_frame = consumer.value().access_unit().frame;
        // Only ReceiveStatus::complete is a delivered unit; fragment/waiting keep reading.
        const auto receive_complete = [&](LogClock::time_point deadline)
            -> std::optional<aa::ipc::VideoAccessUnit> {
            while (LogClock::now() < deadline) {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - LogClock::now());
                const auto status = consumer.value().receive(
                    Milliseconds{std::max<std::int64_t>(1, remaining.count())});
                if (!status.has_value()) {
                    return std::nullopt;
                }
                if (status.value() == aa::ipc::ReceiveStatus::complete) {
                    return consumer.value().access_unit();
                }
            }
            return std::nullopt;
        };
        const auto t_av_start = LogClock::now();
        for (int i = 0; i < 5; ++i) {
            if (!input_sender.send(aa::ipc::InputEvent{aa::ipc::KeyEvent{29 + i, true}}).has_value()) {
                fail_child(100);
            }
        }
        push_channel(99, av_data_message(0x4444, post_idr_body));
        push_channel(99, av_data_message(0x5555, post_p_body));

        {
            const auto input_deadline = LogClock::now() + std::chrono::milliseconds{500};
            bool input_done = false;
            while (LogClock::now() < input_deadline) {
                {
                    std::unique_lock lock(state->mutex);
                    if (state->cv.wait_for(lock, std::chrono::milliseconds{2}, [&] {
                            std::size_t hits = 0;
                            for (const auto &raw : state->sent) {
                                const auto f = aa::transport::decode_frame(raw);
                                if (f.has_value() && f.value().header.channel == 104) {
                                    ++hits;
                                }
                            }
                            return hits >= input_sent_before + 5;
                        })) {
                        input_done = true;
                        break;
                    }
                }
                push_plain(wiredtest::encrypted_control_frame(
                    p::encode(p::PingRequest{2, {}}).value()));
            }
            if (!input_done) {
                fail_child(102);
            }
        }
        if (LogClock::now() - t_av_start >= std::chrono::milliseconds{50}) {
            fail_child(103);
        }
        const auto video_deadline = t_av_start + std::chrono::milliseconds{500};
        const auto v1 = receive_complete(video_deadline);
        const auto v2 = v1 ? receive_complete(video_deadline) : std::nullopt;
        if (!v1 || !v2) {
            fail_child(101);
        }
        // Correlate: the two completed units are exactly the injected 0x4444
        // IDR and 0x5555 P frame, in order, right after the warm-up unit.
        if (v1->frame != warm_frame + 1 || !v1->idr || !ends_with(v1->payload, as_bytes(post_idr_body)) ||
            v2->frame != warm_frame + 2 || v2->idr || v2->payload != as_bytes(post_p_body)) {
            fail_child(110);
        }
        const auto video_elapsed = LogClock::now() - t_av_start;
        const std::chrono::nanoseconds video_hold{aa::audio::kWiredPlayoutDepth.count};
        if (video_elapsed < video_hold) {
            fail_child(113);
        }
        if (video_elapsed >= video_hold + std::chrono::milliseconds{50}) {
            fail_child(114);
        }

        // 2. Audio latency gate (< 200 ms) while stdout is blocked & full,
        // measured to the render sink's write (the playback endpoint this
        // harness can observe), not only to the phone-visible ACK.
        // #90 review 4: the endpoint is the SUCCESSFUL completion of the
        // sink write carrying exactly the injected PCM (a distinct 0x5a
        // pattern), not entry into some write.
        const std::size_t audio_acks_before = count_sent_on_channel(100);
        const std::vector<std::byte> injected(960UL * 2UL * sizeof(std::int16_t), std::byte{0x5a});
        std::size_t completions_before = 0;
        {
            std::lock_guard gate_lock(gate->mutex);
            completions_before = gate->completed_writes.size();
        }
        const auto t_audio_start = LogClock::now();
        const auto t_audio_start_ns = steady_ns();
        push_channel(100, av_data_message(0, injected));
        std::optional<std::int64_t> injected_completed_ns;
        {
            std::unique_lock gate_lock(gate->mutex);
            gate->cv.wait_for(gate_lock, std::chrono::seconds{2}, [&] {
                for (auto k = completions_before; k < gate->completed_writes.size(); ++k) {
                    const auto index = gate->completed_writes[k];
                    if (index >= 1 && index <= gate->pcm.size() && gate->pcm[index - 1] == injected) {
                        injected_completed_ns = gate->completed_ns[k];
                        return true;
                    }
                }
                return false;
            });
        }
        if (!injected_completed_ns) {
            fail_child(111);
        }
        if (*injected_completed_ns - t_audio_start_ns >= 200'000'000) {
            fail_child(112);
        }
        bool audio_acked = false;
        {
            std::unique_lock lock(state->mutex);
            audio_acked = state->cv.wait_for(lock, std::chrono::milliseconds{500}, [&] {
                std::size_t hits = 0;
                for (const auto &raw : state->sent) {
                    const auto f = aa::transport::decode_frame(raw);
                    if (f.has_value() && f.value().header.channel == 100) {
                        ++hits;
                    }
                }
                return hits >= audio_acks_before + 1;
            });
        }
        if (!audio_acked) {
            fail_child(104);
        }
        const auto audio_elapsed = LogClock::now() - t_audio_start;
        if (audio_elapsed >= std::chrono::milliseconds{200}) {
            fail_child(105);
        }

        // Signal parent that all steady-state timed gates passed BEFORE parent drains stdout.
        if (::write(child.control[1], "D", 1) != 1) {
            fail_child(106);
        }
        ::close(child.control[1]);

        g_running.store(false);
        receiver.join();
        input_sender.close();
        consumer.value().close();
        admission_link_state.reset();
        runtime_sink_override = {};
        std::filesystem::remove_all(root);
        std::exit(receiver_code == 0 ? 0 : 107);
    }

    child.exited = static_cast<int>(::syscall(SYS_pidfd_open, child.pid, 0));
    LogChild::close_fd(child.output[1]);
    LogChild::close_fd(child.control[1]);

    char marker = 0;
    const bool done_before_release = log_readable(child.control[0], std::chrono::seconds{8}) &&
        ::read(child.control[0], &marker, 1) == 1 && marker == 'D';
    const int read_flags = ::fcntl(child.output[0], F_GETFL);
    child.io_ok = read_flags >= 0 &&
        ::fcntl(child.output[0], F_SETFL, read_flags | O_NONBLOCK) == 0;
    if (!done_before_release || !child.io_ok) {
        (void)::kill(child.pid, SIGKILL);
        child.forced = true;
    }
    child.finish();

    EXPECT_TRUE(done_before_release)
        << "STEADY_STATE_BLOCKED_ON_FULL_STALLED_STDOUT: child stalled before completing A/V & audio gates";
    EXPECT_TRUE(child.io_ok);
    EXPECT_TRUE(child.eof);
    EXPECT_FALSE(child.forced);
    ASSERT_TRUE(WIFEXITED(child.status)) << child.status;
    EXPECT_EQ(WEXITSTATUS(child.status), 0);
    EXPECT_GE(count_substr(child.bytes, "\"event\":\"runtime_log_dropped\""), 1U);
    EXPECT_GE(sum_runtime_dropped(child.bytes), 5U);
    // The one-shot `active` transition emitted under saturation is delivered
    // once stdout drains, exactly once and before `stopping` (#90 review P1).
    EXPECT_EQ(count_substr(child.bytes, "\"event\":\"active\""), 1U)
        << "ACTIVE_TRANSITION_LOST_UNDER_STDOUT_SATURATION";
    const auto active_at = child.bytes.find("\"event\":\"active\"");
    const auto stopping_at = child.bytes.find("\"event\":\"stopping\"");
    EXPECT_NE(stopping_at, std::string::npos);
    EXPECT_LT(active_at, stopping_at);
    // Every other gate input emitted after saturation also survives (#90 review):
    // the negotiated video_profile (painted_fps_per_window), the session's
    // state transitions (no_session_drop), and the final cumulative decode_stats
    // flushed by video_outlet.close() at teardown.
    EXPECT_GE(count_substr(child.bytes, "\"event\":\"video_profile\""), 1U)
        << "VIDEO_PROFILE_LOST_UNDER_STDOUT_SATURATION";
    EXPECT_GE(count_substr(child.bytes, "\"kind\":\"session_state_changed\""), 1U)
        << "SESSION_STATE_LOST_UNDER_STDOUT_SATURATION";
    EXPECT_GE(count_substr(child.bytes, "{\"event\":\"decode_stats\",\"frame_drops\":"), 1U)
        << "FINAL_DECODE_STATS_LOST_UNDER_STDOUT_SATURATION";
    EXPECT_EQ(count_substr(child.bytes, "\"event\":\"runtime_log_dropped\",\"backpressure\":"),
              count_substr(child.bytes, "\"event\":\"runtime_log_dropped\""));
    // The receiver proves its log complete once stdout drains: no state lost.
    EXPECT_EQ(count_substr(child.bytes, "\"event\":\"log_complete\""), 1U);
    EXPECT_NE(child.bytes.find("\"event\":\"log_complete\",\"runtime_dropped\":"), std::string::npos);
    EXPECT_NE(child.bytes.find(",\"state_overflow\":0,"), std::string::npos);
}

TEST(WiredReceiver, StdoutLogRuntimeRecordsNeverBlockOnFullStalledSinkAndReportDrops) {
    // Given: a stalled sink on a controllable clock and a full queue.
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() {
            p.release();
            LogWriteProbe::active = nullptr;
        }
    } probe_guard{probe};

    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now};
    fill_log_queue(log);

    // When: steady-state runtime records arrive while the sink is stalled and full.
    auto flooded = std::async(std::launch::async, [&] {
        const auto t0 = LogClock::now();
        for (int i = 0; i < 7; ++i) {
            EXPECT_FALSE(log.submit_runtime("{\"event\":\"runtime_probe\"}"));
        }
        return LogClock::now() - t0;
    });
    ASSERT_EQ(flooded.wait_for(std::chrono::milliseconds{500}), std::future_status::ready);
    EXPECT_LT(flooded.get(), std::chrono::milliseconds{50});
    EXPECT_EQ(log.runtime_drops(), 7U);

    // Then: unblocking drains cleanly and emits the in-band summary at t=0.
    probe.release();
    EXPECT_FALSE(log.flush());
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"runtime_log_dropped\""), 1U);
    EXPECT_EQ(sum_runtime_dropped(probe.bytes), 7U);

    // When: a second stall drops records within the 1 s virtual summary interval,
    // emission is throttled until the virtual interval elapses.
    {
        const std::lock_guard lock(probe.mutex);
        probe.released = false;
    }
    fill_log_queue(log);
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(log.submit_runtime("{\"event\":\"runtime_probe_2\"}"));
    }
    EXPECT_EQ(log.runtime_drops(), 9U);
    g_log_fake_ns = 500'000'000; // 500 ms < media_summary_interval (1000 ms)
    probe.release();
    EXPECT_FALSE(log.flush());
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"runtime_log_dropped\""), 1U);

    g_log_fake_ns = 1'000'000'000; // 1000 ms >= media_summary_interval
    EXPECT_FALSE(log.submit_runtime("{\"event\":\"after_interval\"}"));
    EXPECT_FALSE(log.finish());
    EXPECT_TRUE(running.load());
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"runtime_log_dropped\""), 2U);
    EXPECT_EQ(sum_runtime_dropped(probe.bytes), 9U);
    EXPECT_NE(probe.bytes.find("{\"event\":\"after_interval\"}\n"), std::string::npos);
}

TEST(WiredReceiver, StdoutLogStateTransitionsAreParkedNotDroppedOnASaturatedStalledSink) {
    // Given: a stalled sink and a full queue at the moment of activation.
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() {
            p.release();
            LogWriteProbe::active = nullptr;
        }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now};
    fill_log_queue(log);

    // When: one-shot transitions and a droppable runtime record arrive.
    auto submitted = std::async(std::launch::async, [&] {
        const auto t0 = LogClock::now();
        EXPECT_FALSE(log.submit_pending("{\"event\":\"active\",\"startup_ms\":7}"));
        EXPECT_FALSE(log.submit_runtime("{\"event\":\"runtime_probe\"}"));
        EXPECT_FALSE(log.submit_pending("{\"event\":\"err\",\"detail\":\"poll\"}"));
        return LogClock::now() - t0;
    });
    // Then: the caller never waits for the stalled sink.
    ASSERT_EQ(submitted.wait_for(std::chrono::milliseconds{500}), std::future_status::ready);
    EXPECT_LT(submitted.get(), std::chrono::milliseconds{50});
    EXPECT_EQ(log.pending_lossless(), 2U);
    EXPECT_EQ(log.runtime_drops(), 1U);

    // And: a lossless `stopping` queued while transitions are parked waits behind them.
    auto stopping = std::async(std::launch::async, [&] {
        return log.submit("{\"event\":\"stopping\"}");
    });
    EXPECT_EQ(stopping.wait_for(std::chrono::milliseconds{50}), std::future_status::timeout);

    // When: the sink recovers, parked transitions are delivered once, in order,
    // ahead of `stopping`.
    probe.release();
    EXPECT_FALSE(stopping.get());
    EXPECT_FALSE(log.finish());
    EXPECT_EQ(log.pending_lossless(), 0U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"active\""), 1U);
    const auto active_at = probe.bytes.find("{\"event\":\"active\",\"startup_ms\":7}\n");
    const auto err_at = probe.bytes.find("{\"event\":\"err\",\"detail\":\"poll\"}\n");
    const auto stopping_at = probe.bytes.find("{\"event\":\"stopping\"}\n");
    ASSERT_NE(active_at, std::string::npos);
    ASSERT_NE(err_at, std::string::npos);
    ASSERT_NE(stopping_at, std::string::npos);
    EXPECT_LT(active_at, err_at);
    EXPECT_LT(err_at, stopping_at);
    EXPECT_EQ(probe.bytes.find("runtime_probe"), std::string::npos);
}

TEST(WiredReceiver, StdoutLogParkedStateSlotIsBoundedAndCountsOverflow) {
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() {
            p.release();
            LogWriteProbe::active = nullptr;
        }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    // Enable completion_record so the test also pins that overflow suppresses
    // log_complete (StdoutLog.hpp:694, #174).
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {},
                                      aa::wired_receiver::StdoutLog::default_finish_timeout, true};
    fill_log_queue(log);
    constexpr auto cap = aa::wired_receiver::StdoutLog::pending_lossless_capacity;
    for (std::size_t i = 0; i < cap; ++i) {
        EXPECT_FALSE(log.submit_pending("{\"event\":\"err\",\"detail\":\"x\"}"));
    }
    EXPECT_EQ(log.pending_lossless(), cap);
    EXPECT_TRUE(running.load());
    // The first record that cannot park fails closed (#90 + #159, unified): it
    // is counted as state_overflow AND latches ENOBUFS, stopping the owner, so
    // later records are refused with the latched error.
    EXPECT_EQ(log.submit_pending("{\"event\":\"err\",\"detail\":\"x\"}").value(), ENOBUFS);
    EXPECT_FALSE(running.load());
    EXPECT_EQ(log.submit_pending("{\"event\":\"err\",\"detail\":\"x\"}").value(), ENOBUFS);
    EXPECT_EQ(log.pending_lossless(), cap);
    EXPECT_EQ(log.runtime_drops(), 1U);
    EXPECT_EQ(log.state_overflow_drops(), 1U);
    probe.release();
    EXPECT_EQ(log.finish().value(), ENOBUFS);
    EXPECT_EQ(log.latched_error().value(), ENOBUFS);
    // Every parked record still drains, in order, after the latch, and no
    // log_complete proof is emitted after an overflow latch (#174).
    EXPECT_EQ(count_substr(probe.bytes, "{\"event\":\"err\",\"detail\":\"x\"}"), cap);
    EXPECT_EQ(sum_runtime_dropped(probe.bytes), 1U);
    EXPECT_EQ(probe.bytes.find("log_complete"), std::string::npos);
    // The gate-visible loss is named in-band, separately from droppable records.
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"runtime_log_dropped\",\"backpressure\":1,\"state_overflow\":1"), 1U);
}

TEST(WiredReceiver, StdoutLogPendingLosslessByteBoundLatchesOverflow) {
    // 1. Accumulated-bytes ENOBUFS branch (#174): each record individually fits
    // within pending_lossless_byte_capacity, but together they exceed it.
    {
        LogWriteProbe probe;
        LogWriteProbe::active = &probe;
        struct ProbeGuard {
            LogWriteProbe &p;
            ~ProbeGuard() {
                p.release();
                LogWriteProbe::active = nullptr;
            }
        } probe_guard{probe};
        std::atomic<bool> running{true};
        g_log_fake_ns = 0;
        aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {},
                                          aa::wired_receiver::StdoutLog::default_finish_timeout, true};
        fill_log_queue(log);
        const std::string half(aa::wired_receiver::StdoutLog::pending_lossless_byte_capacity / 2, 'b');
        const std::string record = "{\"event\":\"p\",\"pad\":\"" + half + "\"}";
        ASSERT_LE(record.size(), aa::wired_receiver::StdoutLog::pending_lossless_byte_capacity);
        ASSERT_GT(record.size() * 2, aa::wired_receiver::StdoutLog::pending_lossless_byte_capacity);
        EXPECT_FALSE(log.submit_pending(record));
        EXPECT_EQ(log.pending_lossless(), 1U);
        EXPECT_EQ(log.submit_pending(record).value(), ENOBUFS);
        EXPECT_FALSE(running.load());
        EXPECT_EQ(log.state_overflow_drops(), 1U);
        probe.release();
        EXPECT_EQ(log.finish().value(), ENOBUFS);
        EXPECT_EQ(probe.bytes.find("log_complete"), std::string::npos);
    }
    // 2. Single-record EMSGSIZE branch: one record larger than pending_lossless_byte_capacity.
    {
        LogWriteProbe probe;
        LogWriteProbe::active = &probe;
        struct ProbeGuard {
            LogWriteProbe &p;
            ~ProbeGuard() {
                p.release();
                LogWriteProbe::active = nullptr;
            }
        } probe_guard{probe};
        std::atomic<bool> running{true};
        g_log_fake_ns = 0;
        aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {},
                                          aa::wired_receiver::StdoutLog::default_finish_timeout, true};
        fill_log_queue(log);
        const std::string big(aa::wired_receiver::StdoutLog::pending_lossless_byte_capacity / 2, 'b');
        EXPECT_FALSE(log.submit_pending("{\"event\":\"p\",\"pad\":\"" + big + "\"}"));
        EXPECT_EQ(log.submit_pending("{\"event\":\"p\",\"pad\":\"" + big + big + "\"}").value(), EMSGSIZE);
        EXPECT_FALSE(running.load());
        EXPECT_EQ(log.state_overflow_drops(), 1U);
        probe.release();
        EXPECT_EQ(log.finish().value(), EMSGSIZE);
        EXPECT_EQ(probe.bytes.find("log_complete"), std::string::npos);
    }
}

TEST(WiredReceiver, StdoutLogDropSummaryNeverTakesTheSlotAFreedRecordNeeds) {
    // Given: a stalled sink, a full queue and one dropped runtime record, so a
    // runtime_log_dropped summary is due (#90 review P3).
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() {
            p.release();
            LogWriteProbe::active = nullptr;
        }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {1e9, 1e9}};
    fill_log_queue(log);
    EXPECT_FALSE(log.submit_runtime("{\"event\":\"lost\"}"));
    EXPECT_FALSE(log.submit_media("audio_write_completed", "{\"event\":\"lost_media\"}"));
    ASSERT_EQ(log.runtime_drops(), 1U);
    ASSERT_EQ(log.media_drops().backpressure, 1U);
    // When: the sink frees exactly one slot (the blocked front completes and
    // the worker blocks on the next record).
    probe.allow_one();
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.cv.wait_for(lock, std::chrono::seconds{5}, [&] { return probe.calls >= 2; }));
    }
    const auto freed = LogClock::now() + std::chrono::seconds{5};
    while (log.outstanding().second >= aa::wired_receiver::StdoutLog::entry_capacity &&
           LogClock::now() < freed) {
        std::this_thread::yield();
    }
    // Then: the next real record gets the freed slot instead of a summary.
    ASSERT_EQ(log.outstanding().second, aa::wired_receiver::StdoutLog::entry_capacity - 1);
    EXPECT_FALSE(log.submit_runtime("{\"event\":\"after_one_slot\"}"));
    EXPECT_EQ(log.runtime_drops(), 1U);
    probe.release();
    EXPECT_FALSE(log.finish());
    EXPECT_NE(probe.bytes.find("{\"event\":\"after_one_slot\"}\n"), std::string::npos);
    // And: both summaries still arrive (at the latest at finish).
    EXPECT_EQ(sum_runtime_dropped(probe.bytes), 1U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"media_telemetry_dropped\""), 1U);
}

TEST(WiredReceiver, StdoutDiagnosticsParkGateRelevantKindsAndDropOnlyTransportStats) {
    // Given: a stalled, full stdout queue.
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() {
            p.release();
            LogWriteProbe::active = nullptr;
        }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write};
    ActiveStdoutLogBinding binding{log};
    fill_log_queue(log);
    // When: the session emits the diag kinds drive-smoke no_session_drop and
    // recovery-QA dip/retry attribution read, plus periodic transport_stats.
    StdoutDiagnostics diag;
    const auto t0 = LogClock::now();
    diag.emit_json("{\"kind\":\"session_state_changed\",\"to_state\":\"disconnected\"}");
    diag.emit_json("{\"kind\":\"reconnect\",\"retries\":2}");
    diag.emit_json("{\"kind\":\"transport_stats\",\"rx\":1}");
    EXPECT_LT(LogClock::now() - t0, std::chrono::milliseconds{50});
    EXPECT_EQ(log.pending_lossless(), 2U);
    EXPECT_EQ(log.runtime_drops(), 1U);
    // Then: once stdout drains, only transport_stats is lost.
    probe.release();
    EXPECT_FALSE(log.finish());
    EXPECT_EQ(count_substr(probe.bytes,
        "{\"event\":\"diag\",\"kind\":\"session_state_changed\",\"to_state\":\"disconnected\",\"emit_ns\":"), 1U);
    EXPECT_EQ(count_substr(probe.bytes, "{\"event\":\"diag\",\"kind\":\"reconnect\",\"retries\":2,\"emit_ns\":"), 1U);
    EXPECT_EQ(count_substr(probe.bytes, "transport_stats"), 0U);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"runtime_log_dropped\",\"backpressure\":1,\"state_overflow\":0"), 1U);
}

namespace {
// Fills the stalled queue to exactly its byte capacity with 512-byte records.
void fill_log_bytes(aa::wired_receiver::StdoutLog &log) {
    const std::string record(511, 'b');
    for (std::size_t i = 0; i < aa::wired_receiver::StdoutLog::byte_capacity / 512; ++i) {
        ASSERT_FALSE(log.submit(record));
    }
    ASSERT_EQ(log.outstanding().first, aa::wired_receiver::StdoutLog::byte_capacity);
}

bool wait_probe_calls(LogWriteProbe &probe, int calls) {
    // Polled: the probe does not notify when a write enters (it then waits).
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    for (;;) {
        {
            const std::lock_guard lock(probe.mutex);
            if (probe.calls >= calls) { return true; }
        }
        if (std::chrono::steady_clock::now() >= until) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}
} // namespace

TEST(WiredReceiver, StdoutLogParkedStateRecordIsNotBypassedAtTheByteLimit) {
    // Given: a byte-full queue of 512-byte records behind a stalled sink and a
    // parked 1 KiB state record (#90 review P2).
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() { p.release(); LogWriteProbe::active = nullptr; }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {1e9, 1e9}};
    fill_log_bytes(log);
    const std::string err = "{\"event\":\"err\",\"detail\":\"" + std::string(900, 'e') + "\"}";
    EXPECT_FALSE(log.submit_pending(err));
    ASSERT_EQ(log.pending_lossless(), 1U);
    // When: one 512-byte entry drains (too little for the parked head) and a
    // smaller droppable record arrives that would fit the freed bytes.
    probe.allow_one();
    ASSERT_TRUE(wait_probe_calls(probe, 2));
    EXPECT_FALSE(log.submit_runtime(std::string(400, 'r')));
    EXPECT_FALSE(log.submit_media("video_sent", std::string(400, 'm')));
    // Then: neither overtakes the parked head; both are counted as dropped.
    EXPECT_EQ(log.runtime_drops(), 1U);
    EXPECT_EQ(log.media_drops().backpressure, 1U);
    // And: once a second entry drains, the head is promoted in order.
    probe.allow_one();
    ASSERT_TRUE(wait_probe_calls(probe, 3));
    const auto until = LogClock::now() + std::chrono::seconds{5};
    while (log.pending_lossless() != 0 && LogClock::now() < until) { std::this_thread::yield(); }
    EXPECT_EQ(log.pending_lossless(), 0U);
    probe.release();
    EXPECT_FALSE(log.finish());
    EXPECT_EQ(count_substr(probe.bytes, err + "\n"), 1U);
}

TEST(WiredReceiver, StdoutLogDropSummaryNeverTakesFreedByteCapacity) {
    // Given: a byte-full queue and a due drop summary (#90 review P3).
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() { p.release(); LogWriteProbe::active = nullptr; }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {1e9, 1e9}};
    fill_log_bytes(log);
    EXPECT_FALSE(log.submit_runtime("{\"event\":\"lost\"}"));
    ASSERT_EQ(log.runtime_drops(), 1U);
    // When: exactly one 512-byte record's bytes are freed.
    probe.allow_one();
    ASSERT_TRUE(wait_probe_calls(probe, 2));
    const auto until = LogClock::now() + std::chrono::seconds{5};
    while (log.outstanding().first > aa::wired_receiver::StdoutLog::byte_capacity - 512 &&
           LogClock::now() < until) {
        std::this_thread::yield();
    }
    // Then: a 512-byte real record fits; the summary took no queue bytes.
    EXPECT_EQ(log.outstanding().first, aa::wired_receiver::StdoutLog::byte_capacity - 512);
    EXPECT_FALSE(log.submit_runtime(std::string(511, 'n')));
    EXPECT_EQ(log.runtime_drops(), 1U);
    probe.release();
    EXPECT_FALSE(log.finish());
    EXPECT_EQ(sum_runtime_dropped(probe.bytes), 1U);
}

TEST(WiredReceiver, StdoutLogCompletionRecordProvesACleanDrainWithLossAndLag) {
    // Given: a stalled sink on a controllable clock, one record per loss class.
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() { p.release(); LogWriteProbe::active = nullptr; }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {1e9, 1e9},
                                      aa::wired_receiver::StdoutLog::default_finish_timeout, true};
    fill_log_queue(log);
    EXPECT_FALSE(log.submit_runtime("{\"event\":\"lost\"}"));
    EXPECT_FALSE(log.submit_media("audio_write_completed", "{\"event\":\"lost_media\"}"));
    // When: the sink stays stalled for 750 ms of (virtual) time, then drains.
    g_log_fake_ns = 750'000'000;
    probe.release();
    EXPECT_FALSE(log.finish());
    // Then: the very last line is the completion record with every counter.
    const std::string expected =
        "{\"event\":\"log_complete\",\"runtime_dropped\":1,\"state_overflow\":0,\"media_rate_limited\":0,"
        "\"media_backpressure\":1,\"shutdown_dropped\":0,\"max_delivery_lag_ms\":750}\n";
    ASSERT_GE(probe.bytes.size(), expected.size());
    EXPECT_EQ(probe.bytes.substr(probe.bytes.size() - expected.size()), expected);
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"log_complete\""), 1U);
}

// #90 review 4 P2: a drop summary is written only at a record boundary, never
// between the chunks of an oversize lossless record.
TEST(WiredReceiver, StdoutLogDropSummaryNeverSplitsAChunkedRecord) {
    LogWriteProbe probe;
    LogWriteProbe::active = &probe;
    struct ProbeGuard {
        LogWriteProbe &p;
        ~ProbeGuard() { p.release(); LogWriteProbe::active = nullptr; }
    } probe_guard{probe};
    std::atomic<bool> running{true};
    g_log_fake_ns = 0;
    // Every media record is rate-limited (an empty bucket), so each one is a drop.
    aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write, log_fake_now, {1e-9, 0.0}};
    // Given: the first drop summary is out, so the next one waits for its interval.
    EXPECT_FALSE(log.submit_media("audio_write_completed", "{}"));
    probe.release();
    EXPECT_FALSE(log.flush());
    int calls = 0;
    {
        const std::lock_guard lock(probe.mutex);
        probe.released = false;
        calls = probe.calls;
    }
    // When: an oversize record (two chunks) is mid-write and a second summary
    // falls due between its chunks.
    const std::string record =
        "{\"big\":\"" + std::string(aa::wired_receiver::StdoutLog::byte_capacity + 100, 'x') + "\"}";
    std::thread producer([&] { EXPECT_FALSE(log.submit(record)); });
    ASSERT_TRUE(wait_probe_calls(probe, calls + 1));
    EXPECT_FALSE(log.submit_media("audio_write_completed", "{}"));
    g_log_fake_ns = 5'000'000'000;
    probe.release();
    producer.join();
    EXPECT_FALSE(log.flush());
    // Then: the record is intact on one line, and both summaries were written.
    EXPECT_NE(probe.bytes.find(record + "\n"), std::string::npos) << "a drop summary split the record";
    EXPECT_EQ(count_substr(probe.bytes, "\"event\":\"media_telemetry_dropped\""), 2U);
    EXPECT_FALSE(log.finish());
}

// #90 review 5 P3: an oversize record whose tail chunk times out at shutdown
// is ended on its own line and counted once, whether or not a record follows.
TEST(WiredReceiver, StdoutLogTimedOutOversizeTailEndsItsLineAndCountsOnce) {
    for (const bool later_record : {true, false}) {
        SCOPED_TRACE(later_record ? "a record follows" : "nothing follows");
        LogWriteProbe probe;
        LogWriteProbe::active = &probe;
        struct ProbeGuard {
            LogWriteProbe &p;
            ~ProbeGuard() { p.release(); LogWriteProbe::active = nullptr; }
        } probe_guard{probe};
        std::atomic<bool> running{true};
        aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write,
                                          &aa::wired_receiver::StdoutLog::Clock::now, {},
                                          std::chrono::milliseconds{100}, true};
        // Given: the first chunk fills the queue and stalls in the sink, and
        // the owner is stopping, so the tail chunk's wait for space is bounded.
        const std::string record =
            "{\"big\":\"" + std::string(aa::wired_receiver::StdoutLog::byte_capacity, 'x') + "\"}";
        std::error_code cut;
        std::thread producer([&] { cut = log.submit(record); });
        ASSERT_TRUE(wait_probe_calls(probe, 1));
        running.store(false);
        producer.join();
        ASSERT_EQ(cut, std::make_error_code(std::errc::timed_out));
        // When: the sink recovers (and, in one case, another record follows).
        probe.release();
        if (later_record) {
            // Once the first chunk is out, the queue has room again.
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            while (log.outstanding().first != 0 && std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            ASSERT_EQ(log.outstanding().first, 0U);
            EXPECT_FALSE(log.submit("{\"next\":1}"));
        }
        (void)log.finish(std::chrono::seconds{2});
        const std::lock_guard lock(probe.mutex);
        const auto head = record.substr(0, aa::wired_receiver::StdoutLog::byte_capacity);
        // Then: the partial record ends its own line, the next record parses on
        // its own line, and the loss is counted exactly once.
        EXPECT_NE(probe.bytes.find(head + "\n"), std::string::npos) << "the cut record was never ended";
        if (later_record) {
            EXPECT_NE(probe.bytes.find("\n{\"next\":1}\n"), std::string::npos);
        }
        EXPECT_NE(probe.bytes.find("\"shutdown_dropped\":1,"), std::string::npos)
            << probe.bytes.substr(probe.bytes.rfind('{'));
    }
}

// #90 review 4 P2: finish() giving up while the worker writes its final
// summaries must still suppress the completion record.
TEST(WiredReceiver, StdoutLogAbandonedDuringFinalSummariesWritesNoCompletionRecord) {
    auto *probe = new LogWriteProbe; // Intentionally leaked: the worker outlives this test.
    LogWriteProbe::active = probe;
    std::atomic<bool> running{true};
    {
        // An empty queue and one pending media drop: the worker's only write
        // is the drop summary, which stalls in the sink.
        aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write,
                                          &aa::wired_receiver::StdoutLog::Clock::now, {1e-9, 0.0},
                                          aa::wired_receiver::StdoutLog::default_finish_timeout, true};
        EXPECT_FALSE(log.submit_media("audio_write_completed", "{}"));
        ASSERT_TRUE(wait_probe_calls(*probe, 1));
        EXPECT_TRUE(log.finish(std::chrono::milliseconds{100}));
        EXPECT_TRUE(log.timed_out());
    }
    // When: the sink recovers after the abandonment.
    probe->release();
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    {
        const std::lock_guard lock(probe->mutex);
        // Then: the stalled summary lands, but no completion proof follows it.
        EXPECT_NE(probe->bytes.find("media_telemetry_dropped"), std::string::npos) << probe->bytes;
        EXPECT_EQ(probe->bytes.find("log_complete"), std::string::npos) << probe->bytes;
    }
    LogWriteProbe::active = nullptr;
}

TEST(WiredReceiver, StdoutLogAbandonedSinkNeverWritesACompletionRecord) {
    auto *probe = new LogWriteProbe; // Intentionally leaked: the worker outlives this test.
    LogWriteProbe::active = probe;
    std::atomic<bool> running{true};
    {
        aa::wired_receiver::StdoutLog log{running, LogWriteProbe::write,
                                          &aa::wired_receiver::StdoutLog::Clock::now, {},
                                          aa::wired_receiver::StdoutLog::default_finish_timeout, true};
        EXPECT_FALSE(log.submit("{\"event\":\"stuck\"}"));
        // When: finish() gives up on a sink that never returns.
        EXPECT_TRUE(log.finish(std::chrono::milliseconds{100}));
        EXPECT_TRUE(log.timed_out());
    }
    // Then: even after the sink recovers, the detached worker writes no proof.
    probe->release();
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    {
        const std::lock_guard lock(probe->mutex);
        EXPECT_EQ(probe->bytes.find("log_complete"), std::string::npos);
    }
    LogWriteProbe::active = nullptr;
}

// #174: finish() abandoning a stalled sink with parked records reports
// ETIMEDOUT, records queued + parked in undelivered(), and writes no log_complete.
TEST(WiredReceiver, StdoutLogFinishAbandonsStalledSinkWithParkedRecords) {
    // A late writer uses only this test's probe, even if worker exit times out.
    static LogWriteProbe *probe = nullptr;
    ASSERT_EQ(probe, nullptr);
    probe = new LogWriteProbe;
    const auto write = +[](int fd, const void *data, std::size_t size) {
        return LogWriteProbe::write_to_sink(*probe, fd, data, size);
    };
    std::atomic<bool> running{true};
    aa::wired_receiver::StdoutLog log{running, write, &aa::wired_receiver::StdoutLog::Clock::now, {},
                                      aa::wired_receiver::StdoutLog::default_finish_timeout, true};
    fill_log_queue(log);
    EXPECT_TRUE(wait_probe_calls(*probe, 1));
    constexpr std::size_t parked_count = 3;
    for (std::size_t i = 0; i < parked_count; ++i) {
        EXPECT_FALSE(log.submit_pending("{\"event\":\"parked\",\"seq\":" + std::to_string(i) + "}"));
    }
    EXPECT_EQ(log.pending_lossless(), parked_count);
    EXPECT_EQ(log.finish(std::chrono::milliseconds{100}).value(), ETIMEDOUT);
    EXPECT_TRUE(log.timed_out());
    EXPECT_EQ(log.undelivered(), aa::wired_receiver::StdoutLog::entry_capacity + parked_count);
    probe->release();
    ASSERT_TRUE(log.wait_for_worker_exit());

    const std::unique_ptr<LogWriteProbe> finished_probe{std::exchange(probe, nullptr)};
    EXPECT_EQ(finished_probe->bytes.find("log_complete"), std::string::npos);
}

enum class ManagedWiredCase { replace, truncated, hidden, navigation_failure, eof_first, signal_first, link_loss, peer_silent };

static void verify_managed_wired_video(const char* test_name, ManagedWiredCase scenario) {
    const bool start_hidden = scenario == ManagedWiredCase::hidden;
    const bool link_ends = scenario == ManagedWiredCase::link_loss || scenario == ManagedWiredCase::peer_silent;
    const bool managed_stop = link_ends || scenario == ManagedWiredCase::eof_first ||
                              scenario == ManagedWiredCase::signal_first;
    // Exercise the REAL production wired_receiver_main managed dispatch path
    // (fd 3 video handoff + fd 4 input listener + --managed-by + fake USB):
    // 1. Deliver a 32 KiB+ fragmented IDR under unequal negotiated limits.
    // 2. Replace the consumer while consumer 1 is STILL OPEN and push a frame
    //    before sending the replacement handoff over fd 3; verify the active
    //    phone session does not fail or reconnect USB, then deliver a second
    //    fragmented IDR to consumer 2.
    // Re-exec self via fork()+execve() so earlier tests' detached threads never
    // leave mutexes held across fork() (matching run_admission_child above).
    if (std::getenv("AA_TEST_MANAGED_WIRED_CHILD") != nullptr) {
        char directory[] = "/tmp/wired-managed-e2e-XXXXXX";
        const char *created = ::mkdtemp(directory);
        if (!created) { ::_exit(10); }
        const std::filesystem::path root{created};
        const auto store_path = root / "approved.json";
        aa::trust::ApprovedPhoneStore store{store_path};
        if (!store.load().has_value()) { ::_exit(11); }
        const aa::trust::WiredIdentity identity{
            "04e8", "6860", "SYNTHETIC", "TEST", "TEST", "SYNTHETIC", "1-2.1"};
        const auto approved = store.approve(aa::trust::TransportIdentity{identity});
        if (!approved.has_value()) { ::_exit(12); }

        int handoff[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) != 0) {
            ::_exit(13);
        }
        auto input_server = aa::ipc::InputServer::listen(
            aa::ipc::InputSocketPath{(root / "input.sock").string()},
            aa::ipc::InputServerOptions{aa::ipc::current_uid()});
        if (!input_server.has_value()) { ::_exit(14); }

        // Move parent-side handoff[0] and temporary duplicates above fd 4 before
        // installing child fd 3 (handoff) and fd 4 (input listener).
        aa::ipc::SharedFd audio_relay;
        const auto install_worker_fds = [&] {
            const int parent = ::fcntl(handoff[0], F_DUPFD_CLOEXEC, 10);
            const int child = ::fcntl(handoff[1], F_DUPFD_CLOEXEC, 10);
            const int input = ::fcntl(input_server.value().native_handle(), F_DUPFD_CLOEXEC, 10);
            ::close(handoff[0]);
            ::close(handoff[1]);
            if (parent < 0 || child < 0 || input < 0) { ::_exit(15); }
            if (::dup2(child, 3) != 3 || ::dup2(input, 4) != 4) { ::_exit(16); }
            ::close(child);
            ::close(input);
            if (managed_stop) {
                // The supervisor's end of the sound relay; the worker's goes first.
                int pair[2];
                if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) ::_exit(70);
                audio_relay = aa::ipc::SharedFd{pair[0]};
                const aa::ipc::SharedFd theirs{pair[1]};
                if (!aa::tools::send_video_handoff_audio(parent, theirs.get())) ::_exit(71);
            }
            return parent;
        };
        int handoff_parent = install_worker_fds();

        const aa::ipc::VideoSocketPath video_path{(root / "video.sock").string()};
        auto video_server = aa::ipc::VideoServer::listen(
            video_path, aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
        if (!video_server.has_value()) { ::_exit(17); }
        aa::wireless_receiver::ManagedVideoBroker broker{};

        const auto connect_consumer =
            [&](aa::ipc::NegotiatedLimits limits) -> aa::core::Result<aa::ipc::VideoConsumer> {
            const auto before = broker.generation();
            aa::core::Result<aa::ipc::VideoConsumer> consumer{aa::Error{aa::ErrorCode::timeout}};
            std::atomic<bool> done{false};
            std::thread connector([&] {
                consumer = aa::ipc::connect_video_consumer(
                    video_path, {limits, aa::ipc::current_uid(), Milliseconds{2000}});
                done.store(true, std::memory_order_release);
            });
            const auto deadline = LogClock::now() + std::chrono::seconds{4};
            while (broker.generation() == before && !done.load(std::memory_order_acquire) &&
                   LogClock::now() < deadline) {
                if (!broker.has_pending_handshake(video_server.value())) {
                    pollfd pfd{video_server.value().native_handle(), POLLIN, 0};
                    (void)::poll(&pfd, 1, 20);
                } else {
                    std::this_thread::yield();
                }
                (void)broker.poll(video_server.value());
            }
            if (broker.generation() == before) {
                (void)broker.poll(video_server.value());
            }
            connector.join();
            if (!consumer) { return consumer; }
            if (broker.generation() == before) { return aa::Error{aa::ErrorCode::timeout}; }
            return consumer;
        };

        const auto recv_complete = [](aa::ipc::VideoConsumer &c) -> bool {
            for (int i = 0; i < 64; ++i) {
                auto step = c.receive(Milliseconds{2000});
                if (!step.has_value()) { return false; }
                if (step.value() == aa::ipc::ReceiveStatus::complete) { return true; }
            }
            return false;
        };

        runtime_phone = aa::app::wired_phone_identity(identity).value();
        runtime_recovers = false;
        runtime_quiet = false;
        runtime_send_audio = false;
        runtime_send_video = false;
        runtime_connects.store(0);
        runtime_ciphers.store(0);
        g_shutdown.store(false);
        g_running.store(true);
        auto state = std::make_shared<AdmissionState>();
        admission_link_state = state;

        std::vector<std::string> args{
            "aa-wired-receiver", "--no-bus",
            "--managed-by", std::to_string(::getppid()),
            "--port", "1-2.1",
            "--managed-phone-id", std::to_string(approved.value().value),
            "--store", store_path.string(),
            "--audio-playout-ms", "0",
            "--require-video-consumer",
            "--duration-ms", "15000"};
        if (managed_stop) args.emplace_back("--managed-screen-gate");
        std::vector<char *> argv;
        for (auto &arg : args) { argv.push_back(arg.data()); }

        int receiver_code = -1;
        std::thread receiver([&] {
            receiver_code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
        });

        const auto finish_child = [&](int code) {
            if (handoff_parent >= 0) ::close(handoff_parent);
            admission_link_state.reset();
            (void)broker.release_connection(&video_server.value());
            video_server.value().close();
            input_server.value().close();
            std::filesystem::remove_all(root);
            ::_exit(code);
        };
        auto fail_child = [&](int code) {
            g_running.store(false);
            {
                std::lock_guard lock(state->mutex);
                state->closed = true;
                state->cv.notify_all();
            }
            if (receiver.joinable()) receiver.join();
            finish_child(code);
        };

        {
            bool created = false;
            {
                std::unique_lock lock(state->mutex);
                created = state->cv.wait_for(lock, std::chrono::seconds{3},
                                             [&] { return state->created; });
            }
            if (!created) { fail_child(20); }
        }

        std::uint64_t screen_sent{};
        if (start_hidden) {
            // The supervisor seeds guidance policy before admitting the worker.
            if (!aa::tools::send_navigation_focus(handoff_parent, false)) fail_child(61);
            // No video descriptor yet. The supervisor's screen handoff alone
            // must admit this already-started projection and send VERSION.
            if (!aa::tools::sync_wired_screen(handoff_parent, 3, screen_sent)) fail_child(54);
            std::unique_lock lock(state->mutex);
            if (!state->cv.wait_for(lock, std::chrono::seconds{3}, [&] { return !state->sent.empty(); })) {
                lock.unlock();
                fail_child(55);
            }
        }

        // Connect Consumer 1 with unequal limits (4 KiB datagram, 128 KiB AU)
        // and send the handoff over fd 3.
        aa::ipc::NegotiatedLimits custom{};
        custom.max_datagram_payload = 4096U;
        custom.max_access_unit_bytes = 128U * 1024U;
        custom.socket_budget_bytes = 192U * 1024U;
        auto consumer1 = connect_consumer(custom);
        if (!consumer1.has_value()) { fail_child(21); }
        if (scenario == ManagedWiredCase::truncated) {
            // The receiver has ancillary space for four descriptors. The
            // kernel delivers the payload and sets MSG_CTRUNC for this install.
            aa::tools::VideoHandoffPacket packet{
                static_cast<std::uint32_t>(aa::tools::VideoHandoffKind::install),
                custom.max_datagram_payload, custom.max_access_unit_bytes, custom.socket_budget_bytes};
            const std::array<int, 5> fds{broker.client_fd(), broker.state_fd(),
                                         broker.state_fd(), broker.state_fd(), broker.state_fd()};
            alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(fds))> control{};
            iovec iov{&packet, sizeof(packet)};
            msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control.data();
            msg.msg_controllen = control.size();
            auto* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(fds));
            std::memcpy(CMSG_DATA(cmsg), fds.data(), sizeof(fds));
            if (::sendmsg(handoff_parent, &msg, MSG_NOSIGNAL) !=
                static_cast<ssize_t>(sizeof(packet))) { fail_child(50); }

            pollfd exited{handoff_parent, POLLRDHUP, 0};
            if (::poll(&exited, 1, 3000) != 1 ||
                (exited.revents & POLLRDHUP) == 0) { fail_child(51); }
            receiver.join();
            if (receiver_code != 1) { fail_child(52); }

            // Model the supervisor's worker replacement with the same broker
            // and consumer. Redeliver the same generation over the new channel.
            ::close(handoff_parent);
            if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) != 0) {
                ::_exit(53);
            }
            handoff_parent = install_worker_fds();
            state = std::make_shared<AdmissionState>();
            admission_link_state = state;
            runtime_connects.store(0);
            runtime_ciphers.store(0);
            g_running.store(true);
            receiver = std::thread([&] {
                receiver_code = wired_receiver_main(static_cast<int>(argv.size()), argv.data());
            });
        }
        if (!aa::tools::send_video_handoff_install(
                handoff_parent, broker.client_fd(), broker.state_fd(), broker.limits())) {
            fail_child(22);
        }

        // Negotiate fake USB session to active.
        auto cipher = active_test_cipher();
        const auto push_plain = [&](const std::vector<std::byte> &frame) {
            std::lock_guard lock(state->mutex);
            state->inbound.push_back(frame);
            state->cv.notify_all();
        };
        const auto push_channel = [&](std::uint8_t channel, std::vector<std::byte> payload) {
            auto frames = aa::transport::encode_message(
                {channel, aa::transport::MessageKind::specific, std::move(payload)},
                aa::transport::Encryption::encrypted, cipher.get());
            if (!frames.has_value()) { fail_child(23); }
            std::lock_guard lock(state->mutex);
            for (auto &f : frames.value()) { state->inbound.push_back(std::move(f)); }
            state->cv.notify_all();
        };

        namespace p = aa::protocol;
        push_plain(wiredtest::control_frame(p::encode(p::VersionResponse{1, 6, 0}).value()));
        push_plain(wiredtest::control_frame(p::encode(p::EncapsulatedSsl{{std::byte{1}}}).value()));
        push_plain(wiredtest::discovery_request_frame());
        push_plain(wiredtest::open_request_frame(99));
        push_channel(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
        push_channel(99, p::encode(p::AvSinkStart{-7, 0}).value());

        // Build a 32 KiB+ fragmented H.264 IDR (9 datagrams at 4 KiB).
        const auto make_idr = [](std::size_t size, std::uint8_t seed) {
            std::vector<std::byte> body(size);
            body[0] = std::byte{0x00};
            body[1] = std::byte{0x00};
            body[2] = std::byte{0x00};
            body[3] = std::byte{0x01};
            body[4] = std::byte{0x65};
            for (std::size_t i = 5; i < size; ++i) {
                body[i] = static_cast<std::byte>((i * 29U + seed) & 0xFFU);
            }
            return body;
        };
        if (start_hidden || managed_stop) {
            const auto wait_for = [&](const std::vector<std::byte>& expected, std::uint8_t channel = 99) {
                std::unique_lock lock(state->mutex);
                return state->cv.wait_for(lock, std::chrono::seconds{3}, [&] {
                    return std::any_of(state->sent.begin(), state->sent.end(), [&](const auto& bytes) {
                        auto frame = aa::transport::decode_frame(bytes);
                        if (!frame || frame.value().header.channel != channel) return false;
                        auto plain = cipher->open(frame.value().payload);
                        return plain && plain.value() == expected;
                    });
                });
            };
            if (!wait_for(p::encode(p::VideoFocusNotification{p::VideoFocusMode::native, true}).value()))
                fail_child(56);
            if (managed_stop) {
                if (link_ends) {
                    std::lock_guard lock(state->mutex);
                    if (scenario == ManagedWiredCase::peer_silent) {
                        state->closed_code = aa::ErrorCode::transport_peer_silent;
                    }
                    state->closed = true;
                    state->cv.notify_all();
                } else {
                    // Withhold the second stop indication until the phone has
                    // received the encrypted goodbye. Either one must suffice.
                    if (scenario == ManagedWiredCase::eof_first) {
                        ::close(std::exchange(handoff_parent, -1));
                    } else {
                        ::raise(SIGTERM);
                    }
                    if (!wait_for(p::encode(p::ByeByeRequest{p::ByeByeReason::user_selection}).value(), 0))
                        fail_child(70);
                    if (scenario == ManagedWiredCase::eof_first) ::raise(SIGTERM);
                    else ::close(std::exchange(handoff_parent, -1));
                }
                receiver.join();
                if (runtime_connects.load() != 1) fail_child(71);
                if (receiver_code != (link_ends ? 1 : 0)) fail_child(72);
                finish_child(0);
            }
            // Navigation still works while hidden. Check both directions of
            // the worker socket and a regrant without a second phone request.
            if (!wait_for(p::encode(p::NavFocusNotification{p::NavFocusType::native}).value(), 0))
                fail_child(62);
            push_channel(0, {std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}});
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{3};
            while (aa::tools::receive_video_profile_status(handoff_parent) != aa::tools::kNavigationRequestToken) {
                if (std::chrono::steady_clock::now() >= until) fail_child(63);
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            if (!aa::tools::send_navigation_focus(handoff_parent, true)) fail_child(64);
            if (!wait_for(p::encode(p::NavFocusNotification{p::NavFocusType::projected}).value(), 0))
                fail_child(65);
            push_channel(99, av_data_message(0x900, make_idr(512, 0x11)));
            if (!wait_for(p::encode_av_sink_ack(-7).value())) fail_child(57);
            const auto hidden = consumer1.value().receive(Milliseconds{100});
            if (hidden || hidden.error().code() != aa::ErrorCode::timeout) fail_child(58);
            if (!aa::tools::sync_wired_screen(handoff_parent, 4, screen_sent)) fail_child(59);
            if (!wait_for(p::encode(p::VideoFocusNotification{p::VideoFocusMode::projected, true}).value()))
                fail_child(60);
        }
        const auto idr1 = make_idr(32U * 1024U + 111U, 0x17U);
        push_channel(99, av_data_message(0x1000, idr1));

        if (!recv_complete(consumer1.value())) { fail_child(24); }
        if (consumer1.value().access_unit().payload.size() != idr1.size() ||
            consumer1.value().rejected() != 0U) {
            fail_child(25);
        }
        for (std::size_t i = 0; i < idr1.size(); ++i) {
            if (consumer1.value().access_unit().payload[i] != std::to_integer<std::uint8_t>(idr1[i])) {
                fail_child(26);
            }
        }

        const auto count_ch99_data_acks = [&] {
            std::size_t count = 0;
            for (const auto &raw : state->sent) {
                const auto f = aa::transport::decode_frame(raw);
                if (!f.has_value() || f.value().header.channel != 99 ||
                    f.value().header.kind != aa::transport::MessageKind::specific) {
                    continue;
                }
                std::vector<std::byte> plain;
                if (f.value().header.encryption == aa::transport::Encryption::encrypted) {
                    auto opened = cipher->open(f.value().payload);
                    if (!opened.has_value()) { continue; }
                    plain = std::move(opened.value());
                } else {
                    plain.assign(f.value().payload.begin(), f.value().payload.end());
                }
                if (plain.size() >= 2 && plain[0] == std::byte{0x80} &&
                    plain[1] == std::byte{0x04}) {
                    ++count;
                }
            }
            return count;
        };

        // Wait for idr1's specific AvMediaAck (0x8004) on channel 99 BEFORE
        // queuing the gap frame, because recv_complete(consumer1) can finish
        // before AvSink sends idr1's ACK.
        {
            bool acked_idr1 = false;
            {
                std::unique_lock lock(state->mutex);
                acked_idr1 = state->cv.wait_for(lock, std::chrono::seconds{3},
                                                [&] { return count_ch99_data_acks() >= (start_hidden ? 2U : 1U); });
            }
            if (!acked_idr1) { fail_child(26); }
        }

        // Connect Consumer 2 while Consumer 1 is STILL OPEN. Broker retires
        // Consumer 1 immediately, BEFORE we forward Consumer 2 over fd 3.
        auto consumer2 = connect_consumer(custom);
        if (!consumer2.has_value()) { fail_child(27); }

        // Push a frame over fake USB in the gap before fd 3 handoff is sent
        // and wait until AvSink emits the NEXT channel-99 AvMediaAck (0x8004)
        // in state->sent, proving video_outlet.on_message() actually ran against
        // the retired borrowed producer, returned success, and kept the phone
        // session live.
        std::size_t acks_before_gap = 0;
        {
            std::lock_guard lock(state->mutex);
            acks_before_gap = count_ch99_data_acks();
        }
        const auto gap_idr = make_idr(8192U, 0x44U);
        push_channel(99, av_data_message(0x2000, gap_idr));
        {
            bool acked_gap = false;
            {
                std::unique_lock lock(state->mutex);
                acked_gap = state->cv.wait_for(
                    lock, std::chrono::seconds{3},
                    [&] { return count_ch99_data_acks() > acks_before_gap; });
            }
            if (!acked_gap) { fail_child(28); }
        }
        const auto eof1 = consumer1.value().receive(Milliseconds{500});
        if (eof1.has_value() || eof1.error().code() != aa::ErrorCode::transport_closed) {
            fail_child(29);
        }
        if (!g_running.load() || runtime_connects.load() != 1) { fail_child(30); }

        // Now forward Consumer 2 over fd 3 and send a second 32 KiB+ fragmented
        // IDR. Consumer 2 receives it cleanly on the SAME phone session.
        if (!aa::tools::send_video_handoff_install(
                handoff_parent, broker.client_fd(), broker.state_fd(), broker.limits())) {
            fail_child(31);
        }
        const auto idr2 = make_idr(32U * 1024U + 222U, 0x5BU);
        const auto sent_deadline = LogClock::now() + std::chrono::seconds{3};
        bool got_idr2 = false;
        while (!got_idr2 && LogClock::now() < sent_deadline) {
            push_channel(99, av_data_message(0x3000, idr2));
            for (int step = 0; step < 32; ++step) {
                auto rx = consumer2.value().receive(Milliseconds{50});
                if (!rx.has_value()) {
                    if (rx.error().code() == aa::ErrorCode::timeout) { break; }
                    fail_child(32);
                }
                if (rx.value() == aa::ipc::ReceiveStatus::complete) {
                    got_idr2 = true;
                    break;
                }
            }
        }
        if (!got_idr2) { fail_child(33); }
        if (consumer2.value().access_unit().payload.size() != idr2.size() ||
            consumer2.value().rejected() != 0U) {
            fail_child(34);
        }
        for (std::size_t i = 0; i < idr2.size(); ++i) {
            if (consumer2.value().access_unit().payload[i] != std::to_integer<std::uint8_t>(idr2[i])) {
                fail_child(35);
            }
        }
        if (runtime_connects.load() != 1) { fail_child(36); }

        if (scenario == ManagedWiredCase::navigation_failure) {
            // The admission seam refuses every replacement. Observe retirement
            // on the worker socket while the owner is still trying to reopen.
            const auto wait_status = [&](std::string_view expected) {
                const auto until = LogClock::now() + std::chrono::seconds{3};
                do {
                    if (aa::tools::receive_video_profile_status(handoff_parent) == expected) return true;
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                } while (g_running.load() && LogClock::now() < until);
                return false;
            };
            push_channel(0, {std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}});
            if (!wait_status("navigation_request")) fail_child(66);
            {
                std::lock_guard lock(state->mutex);
                state->fail_next_send = true;
            }
            if (!aa::tools::send_navigation_focus(handoff_parent, false)) fail_child(67);
            if (!wait_status("navigation_reset")) fail_child(68);
            const auto until = LogClock::now() + std::chrono::seconds{3};
            while (runtime_connects.load() < 2 && LogClock::now() < until)
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            if (runtime_connects.load() < 2 || !g_running.load()) fail_child(69);
        }

        // Closing the supervisor side of the handoff channel cleanly ends the
        // managed wired worker with exit code 0.
        ::close(std::exchange(handoff_parent, -1));
        receiver.join();
        finish_child(receiver_code == 0 ? 0 : (40 + receiver_code));
    }

    std::string child_env = "AA_TEST_MANAGED_WIRED_CHILD=1";
    std::vector<char *> environment;
    for (char **entry = ::environ; *entry != nullptr; ++entry) {
        environment.push_back(*entry);
    }
    environment.push_back(child_env.data());
    environment.push_back(nullptr);
    std::string executable = "/proc/self/exe";
    std::string filter = std::string{"--gtest_filter=WiredReceiver."} + test_name;
    std::string repeat = "--gtest_repeat=1";
    char *child_argv[]{executable.data(), filter.data(), repeat.data(), nullptr};
    std::fflush(nullptr);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDOUT_FILENO);
            ::close(devnull);
        }
        ::execve(executable.c_str(), child_argv, environment.data());
        ::_exit(91);
    }

    int status = 0;
    const auto deadline = LogClock::now() + std::chrono::seconds{15};
    bool reaped = false;
    while (LogClock::now() < deadline) {
        const pid_t w = ::waitpid(child, &status, WNOHANG);
        if (w == child) {
            reaped = true;
            break;
        }
        if (w < 0 && errno != EINTR) { break; }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    if (!reaped) {
        (void)::kill(child, SIGKILL);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        FAIL() << "ManagedWiredEntryPoint child timed out";
    }
    ASSERT_TRUE(WIFEXITED(status)) << "child terminated abnormally, status=" << status;
    EXPECT_EQ(WEXITSTATUS(status), 0) << "child failed at checkpoint " << WEXITSTATUS(status);
}

TEST(WiredReceiver, ManagedSleepHandoffEofFirst) {
    verify_managed_wired_video("ManagedSleepHandoffEofFirst", ManagedWiredCase::eof_first);
}

TEST(WiredReceiver, ManagedSleepSignalFirst) {
    verify_managed_wired_video("ManagedSleepSignalFirst", ManagedWiredCase::signal_first);
}

TEST(WiredReceiver, ManagedLinkLossDoesNotReopenUsb) {
    verify_managed_wired_video("ManagedLinkLossDoesNotReopenUsb", ManagedWiredCase::link_loss);
}

TEST(WiredReceiver, ManagedSilentPhoneEndsTheWorkerWithoutReopeningUsb) {
    verify_managed_wired_video("ManagedSilentPhoneEndsTheWorkerWithoutReopeningUsb", ManagedWiredCase::peer_silent);
}

TEST(WiredReceiver, ManagedNavigationSendTimeoutRetiresIntentBeforeReopen) {
    verify_managed_wired_video("ManagedNavigationSendTimeoutRetiresIntentBeforeReopen", ManagedWiredCase::navigation_failure);
}

TEST(WiredReceiver, ManagedWiredStartsHiddenAndShowsOnTheSameUsbLink) {
    verify_managed_wired_video("ManagedWiredStartsHiddenAndShowsOnTheSameUsbLink", ManagedWiredCase::hidden);
}

TEST(WiredReceiver, ManagedWiredEntryPointDeliversFragmentedIdrAndSurvivesInPlaceReplacement) {
    verify_managed_wired_video(
        "ManagedWiredEntryPointDeliversFragmentedIdrAndSurvivesInPlaceReplacement", ManagedWiredCase::replace);
}

TEST(WiredReceiver, ManagedWiredEntryPointRecoversFromTruncatedHandoff) {
    verify_managed_wired_video("ManagedWiredEntryPointRecoversFromTruncatedHandoff", ManagedWiredCase::truncated);
}
