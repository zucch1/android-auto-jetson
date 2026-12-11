// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/Decode.hpp>

#include <QMatrix4x4>
#include <QSGRenderNode>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

class QQuickWindow;

namespace aa::display::quick_video {

struct UploadEvent final {
    enum class Stage { queued, fence_seen, superseded, hidden, dropped, failed, quarantined, fault };
    Stage stage{};
    consumer::DecodedFrame frame{};
    std::uint64_t drawn_ns{};
    std::uint64_t observed_ns{};
    unsigned gl_uploads{};
    const char* reason{};
    // #282: the publication this event is about (UploadScene::publish), and
    // for `superseded` the publication that actually replaced it; observed_ns
    // is then the replacement time.
    std::uint64_t publication{};
    std::uint64_t by_publication{};
    std::uint64_t by_frame{};
    std::uint64_t by_timestamp_ns{};
    // fence_seen: observations dropped undelivered just before this one (the
    // backlog was full while telemetry stalled), so the log is incomplete (#292).
    std::uint64_t observations_lost{};
};

using UploadObserver = std::function<void(const UploadEvent&)>;

class UploadScene;
class VideoItem;

// Test seam (#292): drive the watchdog's fence-observation paths without a GPU.
struct UploadSceneTestAccess final {
    // Queues `event` as a pending fence observation. Calling the result marks
    // the fence signalled; the watchdog then reports the observation.
    static std::function<void()> watch_pending_fence(UploadScene& scene, UploadEvent event);
    static void confirm_context_finished(UploadScene& scene);
    // What the render thread does after a swap or context release.
    static void deliver_observations(UploadScene& scene);
    static std::size_t pending_fences(UploadScene& scene);
    // The active delivery deadline's start on the steady clock, or zero if disarmed.
    static std::uint64_t delivery_started_ns(const UploadScene& scene);
    static UploadScene& scene(VideoItem& item); // The item's upload scene (enable_upload first).
    // #290: the scene's pacing clock, publish's watchdog checkpoint, and a
    // held render thread reporting progress (barrier tests).
    static void set_clock(UploadScene& scene, std::function<std::uint64_t()> clock);
    static std::uint64_t frames_expected(const UploadScene& scene);
    static void acknowledge_progress(UploadScene& scene);
};

class UploadScene final {
public:
    explicit UploadScene(UploadObserver observer);
    ~UploadScene();
    // Returns the publication token its events carry (0: not an upload frame).
    std::uint64_t publish(const consumer::DecodedFrame& frame);
    void set_visible(bool visible);
    void clear();
    // #290: a pacing log is set (GUI thread). Off, publications carry no
    // token and pacing-only event times are not taken.
    void set_pacing(bool on) { pacing_.store(on, std::memory_order_relaxed); }
    [[nodiscard]] bool pacing() const { return pacing_.load(std::memory_order_relaxed); }

    // Keep the scene and its watchdog alive across Qt's native window deletion.
    class Teardown final {
    public:
        explicit Teardown(std::shared_ptr<UploadScene> scene);
        ~Teardown();
        Teardown(const Teardown&) = delete;
        Teardown& operator=(const Teardown&) = delete;

    private:
        const std::shared_ptr<UploadScene> scene_;
    };

    struct Pending final {
        std::optional<consumer::DecodedFrame> frame;
        bool detach{};
        bool hidden{};
        std::uint64_t publication{};
    };
    Pending take();
    void emit_event(const UploadEvent& event) const;
    [[nodiscard]] bool faulted() const { return faulted_.load(); }
    // Fence observations dropped undelivered: backlog overflow while telemetry
    // stalled, plus any still queued when the scene is destroyed (#292).
    // Stays readable after the scene is gone.
    [[nodiscard]] std::shared_ptr<const std::atomic<std::uint64_t>> lost_observations() const {
        return lost_observations_;
    }

private:
    friend class UploadNode;
    friend struct UploadSceneTestAccess;
    class Watchdog;
    void fault(const char* reason);
    void draw_started(bool consuming);
    void expect_swap();
    // Pacing-only event time (#290): clock_ when a test set one.
    [[nodiscard]] std::uint64_t pacing_now() const;

    const UploadObserver observer_;
    std::mutex mutex_;
    std::optional<consumer::DecodedFrame> pending_;
    std::uint64_t pending_publication_{};
    std::uint64_t next_publication_{};
    bool visible_{};
    bool detach_{};
    std::atomic<bool> faulted_{};
    std::atomic<bool> pacing_{};
    std::function<std::uint64_t()> clock_;
    // publish's calls to watchdog_->expect_frame() while pacing (a test checkpoint).
    std::uint64_t frames_expected_{};
    // Declared before watchdog_, which counts its final drops on destruction.
    const std::shared_ptr<std::atomic<std::uint64_t>> lost_observations_{
        std::make_shared<std::atomic<std::uint64_t>>(0)};
    std::unique_ptr<Watchdog> watchdog_;
};

class UploadNode final : public QSGRenderNode {
public:
    UploadNode(QQuickWindow* window, std::shared_ptr<UploadScene> scene);
    ~UploadNode() override;
    // `crop`: the normalized part of the frame drawn onto `rect`.
    void sync(QRectF rect, QRectF crop = QRectF(0, 0, 1, 1));
    void prepare() override;
    void render(const RenderState* state) override;
    void releaseResources() override;
    StateFlags changedStates() const override;
    RenderingFlags flags() const override;
    QRectF rect() const override;
    [[nodiscard]] QRectF crop() const { return crop_; }

private:
    class Renderer;
    QQuickWindow* const window_;
    const std::shared_ptr<UploadScene> scene_;
    std::unique_ptr<Renderer> renderer_;
    QMetaObject::Connection after_rendering_;
    QMetaObject::Connection swapped_;
    QMetaObject::Connection invalidated_;
    QRectF rect_;
    QRectF crop_{0, 0, 1, 1};
    QMatrix4x4 model_;
};

// Review of #351: sample coordinates stay inside the crop. For a texture of
// `texels` along one axis, the centres of the first and last texel the crop
// covers (crop edges inset by half a texel, collapsed to the middle when the
// crop is under one texel wide).
struct CropClamp final {
    float min;
    float max;
};
[[nodiscard]] inline CropClamp crop_clamp(double start, double length, double texels) {
    const double half = texels > 0 ? 0.5 / texels : 0.0;
    double low = start + half;
    double high = start + length - half;
    if (low > high) low = high = start + length / 2.0;
    return {static_cast<float>(low), static_cast<float>(high)};
}

// Review of #355: an external NV12 texture (zero copy) is one sampler, so the
// driver may filter the half-resolution chroma plane around the luma sample
// point before converting to RGB. Filtered, the sample also stays between the
// centres of the first and last chroma samples the crop retains (a centre on
// or inside the crop edge), so no chroma sample beyond them gets weight. Chroma
// sample k is centred at luma x 2k + 1 (siting 0.5) or 2k + 0.5 (cosited,
// siting 0), as the importer's siting hints say. An edge at the texture border
// has nothing outside to blend and keeps the luma inset. Unfiltered (drawn
// 1:1), the nearest luma texel's own chroma is sampled: luma inset only.
[[nodiscard]] inline CropClamp external_crop_clamp(double start, double length, double texels, bool filtered,
                                                   bool cosited) {
    auto clamp = crop_clamp(start, length, texels);
    if (!filtered || texels <= 0) return clamp;
    const double offset = cosited ? 0.5 : 1.0;
    const double begin = start * texels;
    const double end = (start + length) * texels;
    constexpr double kEdge = 1e-6;
    if (start > kEdge / texels) {
        const double first = 2.0 * std::ceil((begin - offset) / 2.0 - kEdge) + offset;
        clamp.min = std::max(clamp.min, static_cast<float>(first / texels));
    }
    if (start + length < 1.0 - kEdge / texels) {
        const double last = 2.0 * std::floor((end - offset) / 2.0 + kEdge) + offset;
        clamp.max = std::min(clamp.max, static_cast<float>(last / texels));
    }
    if (clamp.min > clamp.max) {
        clamp.min = clamp.max = static_cast<float>(start + length / 2.0);
    }
    return clamp;
}

} // namespace aa::display::quick_video
