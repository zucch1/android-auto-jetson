// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/ipc/AudioChannel.hpp>
#include <aa/ipc/PeerCredentials.hpp>
#include <aa/ipc/ResourceGrants.hpp>
#include <aa/ipc/SharedFd.hpp>

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace aa::ipc {

// Signals to the controller only (docs/audio-handoff.md §2.1). ControlService
// fills in the registration and its connection.
struct AudioFocusRequested final {
    BusName to{};
    std::uint64_t incarnation{};
    core::ConsumerId registration{};
    std::uint64_t session{}, grant{}, request{};
    std::uint32_t type{};
};
struct AudioStateChanged final {
    BusName to{};
    std::uint64_t incarnation{};
    core::ConsumerId registration{};
    std::uint64_t session{}, grant{};
    std::string state{}, cause{};
};
using AudioEvent = std::variant<AudioFocusRequested, AudioStateChanged>;

struct AudioEndpoint final {
    SharedFd fd{};
    std::uint32_t version{}, max_payload{};
};

// The way back to the phone. Neither may block or call AudioControl.
struct AudioPhone final {
    // Gives back one delivery's credit, called once per token. The transport
    // drops a token whose channel generation is no longer current.
    std::function<void(audio::Byte role, std::uint64_t token)> credit{};
    // False while it can't be written yet. AudioControl then tries again.
    std::function<bool(std::uint32_t state, bool unsolicited)> focus{};
};

// The audio handoff's control (docs/audio-handoff.md §§2, 5-8): one grant's
// sound, its endpoint and both retirement proofs. ResourceGrantCore keeps the
// grant's state, deadlines and operation numbers, this only reports to it.
// Thread: the ControlService thread, and never blocks.
class AudioControl final : public ResourceProofHooks {
public:
    using Time = ResourceGrantCore::Clock::time_point;
    static constexpr std::uint32_t kVersion = 3;
    static constexpr std::chrono::milliseconds kAttachLimit{2000};
    static constexpr std::chrono::milliseconds kFocusLimit{2000};
    static constexpr std::size_t kGrantsKept = 64;
    // Deliveries a role may have waiting outside the grant's budget.
    static constexpr std::size_t kMaxWaiting = 64;
    static constexpr int kRecordsPerTurn = 64;

    explicit AudioControl(AudioPhone phone = {}) : phone_(std::move(phone)) {}

    // --- Transport side. Every call names the session it belongs to. ---
    // `window` is the credits per role: 1 on USB, 4 on Wi-Fi.
    std::uint64_t begin_session(std::uint32_t window, Time now);
    // The same, and from here credits and focus go to `phone`.
    std::uint64_t begin_session(std::uint32_t window, Time now, AudioPhone phone);
    void end_session(std::uint64_t session, Time now); // the link is gone
    // False is a protocol error of the phone, and ends its session. `arrived`
    // is when the transport took it from the phone, if that was earlier.
    [[nodiscard]] bool deliver(std::uint64_t session, audio::Byte role, std::uint64_t token,
                               std::uint64_t phone_us, audio::Bytes pcm, Time now,
                               Time arrived = Time::max());
    void stop(std::uint64_t session, audio::Byte role, Time now);
    void phone_focus(std::uint64_t session, std::uint32_t type, Time now);
    // Reads reports, sends, checks deadlines. Call when descriptor() is
    // readable and at least every 20 ms. One exception: the Wi-Fi goodbye after
    // a session may take about 250 ms. That delays only the retirement proof.
    void poll(Time now);
    [[nodiscard]] int descriptor() const noexcept;
    [[nodiscard]] std::uint64_t session() const noexcept { return session_; }
    [[nodiscard]] bool has_endpoint() const noexcept { return endpoint_.has_value(); }

    // --- ControlService side. The caller is the active registration. ---
    // `clock` is for hooks that the core calls without the time.
    void bind(ResourceGrantCore& grants, std::function<void(AudioEvent)> emit, std::function<Time()> clock);
    // The caller is gone. Ends the session, and notes what the next one may confirm.
    void registration_ended(Time now);
    [[nodiscard]] core::Result<std::uint64_t> grant(
        core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t want_id,
        std::uint64_t replaces, const std::map<std::string, std::string>& terms, Time now);
    void resource_changed(const ResourceChangedEvent& event);
    [[nodiscard]] core::Result<AudioEndpoint> open(
        core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t grant,
        std::uint64_t session, std::uint32_t version, std::uint32_t max_payload, Time now);
    [[nodiscard]] core::Result<void> confirm_retired(
        core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t grant,
        std::uint64_t session, std::string_view proof, Time now);
    [[nodiscard]] core::Result<void> reply_focus(
        core::ConsumerId caller, std::uint64_t incarnation, std::uint64_t registration,
        std::uint64_t session, std::uint64_t grant, std::uint64_t request, std::uint32_t state);
    [[nodiscard]] core::Result<void> set_focus(
        std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session, std::uint32_t state);
    void describe_resources(std::map<std::string, std::string>& out) const;
    void describe_grant(std::uint64_t grant, std::map<std::string, std::string>& out,
                        Time now) const;
    // A later registration may read and confirm the endpoint whose retirement
    // was still pending when the one before it ended (§7.2).
    [[nodiscard]] bool left_behind(std::uint64_t grant) const noexcept { return grant && grant == left_behind_; }

    // --- ResourceProofHooks ---
    [[nodiscard]] bool handles(ResourceKind kind) const override { return kind == ResourceKind::audio; }
    [[nodiscard]] RetireOutcome begin_retire(const OperationFence& fence,
                                             std::string_view reason) override;
    // An attempt is closed in the same step that ends its operation, so no
    // acquisition can complete late.
    void retire_late_effect(const OperationFence&) override {}

private:
    using U64 = audio::U64;
    using U32 = audio::U32;
    using Byte = audio::Byte;
    struct Stats {
        U64 suspected{}, suspected_ns{}, latency_ns{};
    };
    // What GetGrant answers, kept after the grant.
    struct Record {
        Record(U32 capacity_ms) : ledger(capacity_ms, 1) {}
        audio::Ledger ledger;
        std::array<Stats, 4> stats{};
        U64 requests{}, replies{}, set{}, timeouts{};
    };
    struct Delivery {
        U64 id{}, token{}, phone_us{}, arrival{};
        U32 frames{}, sent{};
        audio::Timing timing{};
        std::vector<Byte> pcm{}; // only until the grant's own memory takes it
    };
    struct Stream {
        U64 id{}, sent{};
        bool started{};
        U32 end{};
        std::deque<Delivery> deliveries{};
    };
    struct Mark {
        U64 stream{}, end{}, arrival{};
    };
    struct Lane {
        std::vector<Byte> memory{}; // the whole capacity, taken with the grant
        U64 written{}, read{};
        std::deque<std::variant<Delivery, U32>> waiting{}; // U32: END reason
        std::deque<Stream> streams{};
        std::deque<U64> owed{};
        std::deque<Mark> marks{};
        bool open{};
    };
    struct Flow {
        U64 grant{};
        core::ConsumerId registration{};
        U32 capacity_ms{};
        std::array<Lane, 4> lanes{};
        bool revoked{};
    };
    struct Endpoint {
        SharedFd fd{};
        OperationFence fence{};
        audio::Attach expected{};
        audio::Reports reports;
        Time deadline{};
        U64 sequence{};
        bool attached{}, unwritable{}, closed{}, confirmed{};
    };
    struct FocusRequest {
        U64 id{};
        Time deadline{};
    };

    [[nodiscard]] bool live() const noexcept { return flow_ && !flow_->revoked; }
    Record& record() { return records_.at(flow_->grant); }
    void waive(Byte role, const Delivery& delivery, bool credited);
    void waive_waiting(bool credited);
    void end_stream(Byte role, U32 reason);
    void admit(Time now);
    void release_credits(Time now);
    void send();
    [[nodiscard]] bool write(audio::Block block);
    void receive(Time now, int limit = kRecordsPerTurn);
    void observe(const audio::Position& position);
    void fail(std::string_view state, std::string_view cause, Time now);
    void retire(U32 reason, Time now);
    [[nodiscard]] bool settled();
    void say(U32 state, bool unsolicited);
    void flush_focus();
    void set_state(std::string_view state, std::string_view cause);
    void watch_pressure(Time now);

    AudioPhone phone_;
    ResourceGrantCore* grants_{};
    std::function<void(AudioEvent)> emit_{};
    U64 session_{}, last_session_{};
    U32 window_{1};
    audio::Clock clock_{};
    std::array<U64, 4> ungranted_{};
    std::map<U64, Record> records_{};
    std::unique_ptr<Flow> flow_{};
    std::unique_ptr<Flow> reserved_{}; // for the grant that waits to replace
    std::optional<Endpoint> endpoint_{};
    U64 left_behind_{}; // a grant
    bool retiring_{}, attempt_failed_{};
    U64 next_stream_{1}, next_delivery_{1}, next_request_{1};
    std::optional<FocusRequest> request_{};
    std::optional<std::pair<U32, bool>> focus_out_{};
    std::string state_{"unattached"};
    std::optional<Time> pressed_{};
    std::function<Time()> clock_now_{};
};

} // namespace aa::ipc
