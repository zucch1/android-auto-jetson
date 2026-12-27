// SPDX-License-Identifier: GPL-3.0-or-later
#include "Platform.hpp"
#include "../RevocationLog.hpp"
#include <condition_variable>
#include <iostream> // IWYU pragma: keep
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <future>

namespace aa::helper::nm {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto device_interface = "org.freedesktop.NetworkManager.Device";
}
struct Backend::Impl final {
    Policy policy;
    std::string address;
    std::unique_ptr<Commands> commands;
    std::mutex mutex;
    std::condition_variable changed;
    bool wanted{}, exiting{}, revoke_pending{}, revoke_done{}, rotated{}, rekey_pending{};
    std::uint64_t generation{};
    std::uint64_t revoking_phone{};
    State state{State::inactive};
    std::unique_ptr<Connection> connection;
    std::string device;
    bool protected_interface{};
    bool owned_table{};
    // An install or removal reported failure, which does not prove it had no
    // effect: ask the kernel before anything else touches the table (#519).
    // Only ever set while no AP of ours is up.
    bool table_unsettled{};
    bool reconciled{};
    bool busy{};
    bool quarantined{};
    bool deactivating{};
    ApSnapshot activation;
    struct SnapshotJob {
        std::promise<core::Result<ApSnapshot>> result;
        SnapshotDeadline deadline;
        SnapshotDeadline authority_deadline;
    };
    std::shared_ptr<SnapshotJob> snapshot_job;
    struct FenceJob {
        std::promise<bool> result;
        std::uint64_t epoch;
        std::function<void()> send;
        SnapshotDeadline deadline;
    };
    std::shared_ptr<FenceJob> fence_job;
    std::uint64_t validated_epoch{};
    std::pair<std::string, std::string> validated_endpoint;
    SnapshotDeadline validated_deadline;
    struct BaselineSample {
        ApBaseline value{ApBaseline::pending};
        std::unique_ptr<Connection> probe;
    };
    struct BaselineJob {
        std::uint64_t epoch{};
        bool claimed{};
        bool verifying{};
        std::optional<ApBaseline> value;
        std::unique_ptr<Connection> probe;
        Clock::time_point completed_at{};
    };
    std::shared_ptr<BaselineJob> baseline_job;
    std::thread worker;
    Impl(Policy provision, std::string bus, std::unique_ptr<Commands> runner)
        : policy(std::move(provision)), address(std::move(bus)), commands(std::move(runner)),
          worker([this] { run(); }) {}
    ~Impl() {
        std::shared_ptr<BaselineJob> dropped;
        { const std::lock_guard lock{mutex}; exiting = true; wanted = false; ++generation; dropped = std::move(baseline_job); }
        dropped.reset();
        changed.notify_all(); worker.join();
    }
    bool current(std::uint64_t epoch) {
        const std::lock_guard lock{mutex};
        return wanted && !exiting && epoch == generation;
    }
    void publish(State value) {
        const std::lock_guard lock{mutex}; state = value; changed.notify_all();
    }
    // Worker only, serialized behind activation, credential sends and stop().
    // A fresh helper may inherit a table or a still-active profile. Never run
    // reconcile() here: this query must not remove even a known table.
    BaselineSample inspect_baseline() {
        if (deactivating) return {ApBaseline::pending, {}};
        if (protected_interface || owned_table || quarantined) return {ApBaseline::quarantine, {}};
        if (activation.generation) return {ApBaseline::pending, {}};
        const auto tables = commands->run({"/usr/sbin/nft", "list", "tables", "inet"});
        if (!tables) return {ApBaseline::unavailable, {}};
        if (tables.value().find("table inet aa_receiver_ap") != std::string::npos)
            return {ApBaseline::quarantine, {}};
        auto probe = std::make_unique<Connection>(address);
        if (!probe->healthy()) return {ApBaseline::unavailable, {}};
        const auto path = probe->device(policy.interface);
        if (path.empty() || probe->number_property(path, device_interface, "DeviceType") != 2 ||
            probe->text_property(path, device_interface, "Interface") != policy.interface)
            return {ApBaseline::unavailable, {}};
        const auto active = probe->text_property(path, device_interface, "ActiveConnection");
        if (active.empty()) return {ApBaseline::unavailable, {}};
        if (active != "/") {
            // A station uplink may already be up when the grantor connects.
            const auto uuid = probe->text_property(active, "org.freedesktop.NetworkManager.Connection.Active", "Uuid");
            if (!g_uuid_string_is_valid(uuid.c_str()) || g_ascii_strcasecmp(uuid.c_str(), kApUuid) == 0)
                return {ApBaseline::unavailable, {}};
        }
        if (probe->device(policy.interface) != path ||
            probe->text_property(path, device_interface, "ActiveConnection") != active || !probe->healthy())
            return {ApBaseline::unavailable, {}};
        // Refresh the device and owner on the next acquisition. A previous
        // idle connection may have been pinned to an older NM incarnation.
        reconciled = false;
        return {ApBaseline::clean, std::move(probe)};
    }
    bool device_idle() {
        const auto active = connection->text_property(device, device_interface, "ActiveConnection");
        if (active == "/") return true;
        if (!active.empty()) {
            const std::lock_guard lock{mutex};
            busy = true;
        }
        return false;
    }
    bool reconcile() {
        connection = std::make_unique<Connection>(address);
        if (!connection->healthy()) return false;
        device = connection->device(policy.interface);
        if (device.empty() || connection->number_property(device, device_interface, "DeviceType") != 2 ||
            connection->text_property(device, device_interface, "Interface") != policy.interface ||
            !device_idle()) return false;
        const auto table = inspect_table();
        if (table == Table::unknown || table == Table::foreign) return false;
        if (table == Table::owned) {
            owned_table = protected_interface = true;
            if (!remove_rules()) return false;
        }
        reconciled = true;
        return true;
    }
    enum class Table { unknown, absent, foreign, owned };
    Table inspect_table() {
        const auto tables = commands->run({"/usr/sbin/nft", "list", "tables", "inet"});
        if (!tables) return Table::unknown;
        if (tables.value().find("table inet aa_receiver_ap\n") == std::string::npos) return Table::absent;
        const auto table = commands->run({"/usr/sbin/nft", "list", "table", "inet", "aa_receiver_ap"});
        if (!table) return Table::unknown;
        const auto& text = table.value();
        const auto body = text.find("table inet aa_receiver_ap {");
        if (body == std::string::npos) return Table::foreign;
        // The tag must be the table's own comment, ahead of any chain or set:
        // the same text on a rule inside does not make the table ours.
        const auto tag = text.find("comment \"aa-system-helper-v1\"", body);
        return tag != std::string::npos && tag < text.find('{', text.find('{', body) + 1) ? Table::owned : Table::foreign;
    }
    bool settle_table() {
        if (!table_unsettled) return true;
        const auto table = inspect_table();
        if (table == Table::unknown) return false;
        if (table == Table::owned) { owned_table = true; return remove_rules(); }
        // Absent, or foreign: the atomic install or the removal left nothing of ours.
        owned_table = protected_interface = quarantined = table_unsettled = false;
        return true;
    }
    bool remove_rules() {
        if (!owned_table) return true;
        if (!commands->run({"/usr/sbin/nft", "-f", "-"}, "delete table inet aa_receiver_ap\n")) {
            table_unsettled = true;
            return false;
        }
        owned_table = protected_interface = quarantined = table_unsettled = false;
        return true;
    }
    bool quarantine_input() {
        return commands->run({"/usr/sbin/nft", "-f", "-"},
            "flush chain inet aa_receiver_ap input\n"
            "add rule inet aa_receiver_ap input tcp dport " + std::to_string(policy.port) + " drop\n"
            "add rule inet aa_receiver_ap input iifname \"" + policy.interface + "\" drop\n").has_value();
    }
    bool stop() {
        deactivating = false;
        wipe(activation.password); activation.generation = 0;
        // No AP to shut down and no proof that the table is ours to quarantine.
        if (table_unsettled) return settle_table();
        if (protected_interface && !quarantined) quarantined = quarantine_input();
        if (!connection || device.empty()) return !protected_interface;
        const auto result = connection->stop(device);
        if (result == Connection::StopStatus::pending) {
            deactivating = quarantined;
            return false;
        }
        if (result != Connection::StopStatus::stopped) return false;
        return remove_rules();
    }
    bool start(std::uint64_t epoch) {
        deactivating = false;
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        if (!settle_table()) return false;
        if (!reconciled && !reconcile()) return false;
        if (!connection || !connection->healthy()) return false;
        if (!device_idle()) return false;
        if (!current(epoch) || !eligible(policy, *commands)) return false;
        // A fresh in-memory SSID/PSK per activation: credentials released for an
        // earlier activation never admit a station to this one.
        const auto secret = fresh_credentials();
        if (!secret || !current(epoch)) return false;
        if (!commands->run({"/usr/sbin/nft", "-f", "-"}, firewall(policy))) {
            // The rules may be in place: stay protected until stop() settles it.
            table_unsettled = protected_interface = true;
            reconciled = false;
            return false;
        }
        owned_table = protected_interface = true;
        if (!current(epoch) || Clock::now() >= deadline || !connection->start(policy, secret.value(), device)) return false;
        while (current(epoch) && Clock::now() < deadline) {
            if (!connection->healthy()) return false;
            if (connection->active()) {
                if (!actual_channel(policy, *commands) || Clock::now() >= deadline) return false;
                const std::lock_guard lock{mutex};
                if (wanted && !exiting && generation == epoch) {
                    activation = ApSnapshot{{secret.value().ssid, secret.value().psk.view(), {}, {}, policy.port, epoch}};
                    state = State::active; return true;
                }
                return false;
            }
            std::unique_lock lock{mutex}; changed.wait_for(lock, std::chrono::milliseconds(50));
        }
        return false;
    }
#include "BackendWorker.inc"
};
Backend::Backend(Policy policy, std::string address, std::unique_ptr<Commands> commands)
    : impl_(std::make_unique<Impl>(std::move(policy), std::move(address), std::move(commands))) {}
Backend::~Backend() = default;
ApBaseline Backend::ap_baseline() {
    const auto deadline = Clock::now() + std::chrono::milliseconds(450);
    std::shared_ptr<Impl::BaselineJob> dropped;
    std::unique_lock lock{impl_->mutex};
    if (impl_->wanted && impl_->state == State::unavailable && impl_->busy)
        return ApBaseline::busy;
    if (impl_->wanted || impl_->exiting || impl_->revoke_pending || impl_->snapshot_job ||
        impl_->fence_job) {
        dropped = std::move(impl_->baseline_job);
        return ApBaseline::pending;
    }
    if (impl_->baseline_job && !impl_->baseline_job->verifying) {
        const bool stale_epoch = impl_->baseline_job->epoch != impl_->generation;
        const bool stale_value = impl_->baseline_job->value.has_value() &&
            (*impl_->baseline_job->value == ApBaseline::pending ||
             Clock::now() - impl_->baseline_job->completed_at > std::chrono::seconds(3));
        if (stale_epoch || stale_value) dropped = std::move(impl_->baseline_job);
    }
    // By value: pins the job while the owner check runs unlocked (#444 review).
    auto deliver = [&](std::shared_ptr<Impl::BaselineJob> job) -> ApBaseline {
        const auto result = *job->value;
        if (result != ApBaseline::clean) {
            if (impl_->baseline_job == job) dropped = std::move(impl_->baseline_job);
            return result;
        }
        if (job->verifying) return ApBaseline::pending;
        auto probe = std::move(job->probe);
        if (!probe) {
            if (impl_->baseline_job == job) dropped = std::move(impl_->baseline_job);
            return ApBaseline::unavailable;
        }
        job->verifying = true;
        lock.unlock();
        const auto status = probe->verify_owner(deadline);
        lock.lock();
        job->verifying = false;
        if (impl_->exiting || impl_->wanted || impl_->revoke_pending || impl_->generation != job->epoch) {
            if (impl_->baseline_job == job) dropped = std::move(impl_->baseline_job);
            lock.unlock();
            return ApBaseline::pending;
        }
        if (status == Connection::OwnerStatus::pending) {
            if (impl_->baseline_job == job) job->probe = std::move(probe);
            lock.unlock();
            return ApBaseline::pending;
        }
        if (impl_->baseline_job == job) dropped = std::move(impl_->baseline_job);
        lock.unlock();
        return status == Connection::OwnerStatus::current ? ApBaseline::clean : ApBaseline::unavailable;
    };
    if (impl_->baseline_job && impl_->baseline_job->value.has_value()) {
        return deliver(impl_->baseline_job);
    }
    if (!impl_->baseline_job) {
        impl_->baseline_job = std::make_shared<Impl::BaselineJob>();
        impl_->baseline_job->epoch = impl_->generation;
        impl_->changed.notify_all();
    }
    auto job = impl_->baseline_job;
    const auto ready = impl_->changed.wait_until(lock, deadline, [this, &job] {
        return job->value.has_value() || impl_->exiting || impl_->wanted ||
            impl_->revoke_pending || impl_->generation != job->epoch;
    });
    if (impl_->exiting || impl_->wanted || impl_->revoke_pending || impl_->generation != job->epoch) {
        if (impl_->baseline_job == job) dropped = std::move(impl_->baseline_job);
        return ApBaseline::pending;
    }
    if (!ready || !job->value.has_value()) return ApBaseline::pending;
    return deliver(job);
}
bool Backend::snapshot_current(std::uint64_t epoch) {
    return with_snapshot(epoch, [] {});
}
bool Backend::with_snapshot(std::uint64_t epoch, const std::function<void()>& send) {
    auto job = std::make_shared<Impl::FenceJob>();
    auto result = job->result.get_future();
    {
        const std::lock_guard lock{impl_->mutex};
        if (!epoch || epoch != impl_->generation || epoch != impl_->validated_epoch || !impl_->wanted || impl_->exiting ||
            impl_->revoke_pending || impl_->state != State::active || impl_->fence_job) return false;
        job->epoch = epoch; job->send = send; job->deadline = impl_->validated_deadline;
        if (job->deadline.expired()) return false;
        job->deadline.until = std::min(job->deadline.until, job->deadline.now() + std::chrono::milliseconds(400));
        impl_->fence_job = job; impl_->changed.notify_all();
    }
    // The callback borrows caller storage, so drain the worker even on expiry.
    return result.get();
}
core::Result<ApSnapshot> Backend::ap_snapshot() {
    return ap_snapshot({});
}
core::Result<ApSnapshot> Backend::ap_snapshot(const SnapshotDeadline& deadline) {
    if (deadline.expired()) return Error{ErrorCode::helper_unavailable};
    auto job = std::make_shared<Impl::SnapshotJob>();
    job->deadline = deadline;
    job->authority_deadline = deadline;
    job->deadline.until = std::min(deadline.until, deadline.now() + std::chrono::milliseconds(400));
    auto result = job->result.get_future();
    {
        const std::lock_guard lock{impl_->mutex};
        if (!impl_->wanted || impl_->exiting || impl_->revoke_pending || impl_->state != State::active || impl_->snapshot_job)
            return Error{ErrorCode::helper_unavailable};
        impl_->snapshot_job = job; impl_->changed.notify_all();
    }
    while (result.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
        if (job->deadline.expired()) return Error{ErrorCode::helper_unavailable};
    }
    if (job->deadline.expired()) return Error{ErrorCode::helper_unavailable};
    auto snapshot = result.get();
    if (!snapshot) return Error{ErrorCode::helper_unavailable};
    return snapshot;
}
core::Result<State> Backend::apply(Action action, std::uint32_t channel) {
    std::shared_ptr<Impl::BaselineJob> dropped;
    const std::lock_guard lock{impl_->mutex};
    switch (action) {
    case Action::acquire_ap:
        if (channel != impl_->policy.channel || impl_->revoke_pending) return Error{ErrorCode::helper_rejected};
        if (!impl_->wanted) {
            impl_->busy = false; impl_->wanted = true; ++impl_->generation; dropped = std::move(impl_->baseline_job);
            impl_->state = State::inactive;
            impl_->changed.notify_all();
        }
        return impl_->state;
    case Action::ap_status: return impl_->state;
    case Action::release_ap:
        impl_->wanted = false; ++impl_->generation; dropped = std::move(impl_->baseline_job); impl_->state = State::unavailable;
        impl_->changed.notify_all(); return State::unavailable;
    case Action::usb_status:
    case Action::modem_status: return State::unavailable;
    default: return Error{ErrorCode::helper_unavailable};
    }
}
void Backend::rekey(std::uint64_t epoch) {
    std::shared_ptr<Impl::BaselineJob> dropped;
    const std::lock_guard lock{impl_->mutex};
    if (!epoch || epoch != impl_->generation || !impl_->wanted || impl_->exiting || impl_->revoke_pending) return;
    impl_->rekey_pending = true; ++impl_->generation; dropped = std::move(impl_->baseline_job); impl_->validated_epoch = 0;
    impl_->state = State::inactive; impl_->changed.notify_all();
}
void Backend::cleanup() noexcept {
    std::shared_ptr<Impl::BaselineJob> dropped;
    const std::lock_guard lock{impl_->mutex};
    impl_->wanted = false; ++impl_->generation; dropped = std::move(impl_->baseline_job); impl_->state = State::unavailable; impl_->changed.notify_all();
}
core::Result<void> Backend::revoke(std::uint64_t phone) {
    std::shared_ptr<Impl::BaselineJob> dropped;
    std::unique_lock lock{impl_->mutex};
    if (impl_->revoke_done && impl_->revoking_phone == phone) return {};
    if (impl_->revoke_pending && impl_->revoking_phone != phone) {
        lock.unlock();
        log_revocation_failure("system-helper: AP revoke blocked by another pending revocation");
        return Error{ErrorCode::helper_revocation_pending};
    }
    if (!impl_->revoke_pending) {
        impl_->revoking_phone = phone; impl_->revoke_done = false; impl_->rotated = false;
        impl_->revoke_pending = true; impl_->wanted = false; ++impl_->generation; dropped = std::move(impl_->baseline_job); impl_->changed.notify_all();
    }
    if (impl_->changed.wait_for(lock, std::chrono::milliseconds(250), [this] { return impl_->revoke_done; })) return {};
    lock.unlock();
    log_revocation_failure("system-helper: AP revoke did not confirm rotation and shutdown within 250 ms");
    return Error{ErrorCode::helper_revocation_pending};
}
}
