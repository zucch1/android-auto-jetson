// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/ContentMargins.hpp>
#include <optional>
#include <string>
#include <aa/diagnostics/PacingLog.hpp>
#include <aa/display/Display.hpp>
#include <aa/display/PresentationPacing.hpp>
#include <aa/display/TelemetryWriter.hpp>
#include <aa/display/UploadPacing.hpp>
#include <aa/ipc/TestVideoUiConfig.hpp>

#include <QImage>
#include <QRect>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <QTimer>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

class QPainter;
class QEvent;
class QQuickWindow;
class QScreen;
namespace aa::display::quick_video { class VideoItem; class UploadScene; }

namespace aa::display::qt_adapter {

// Presentation-rate meter for the HUD: counts presentations over >= 1 s
// windows; a reading expires once no presentation has arrived for kStaleNs,
// so a stalled stream never keeps showing its last rate.
class FpsMeter final {
public:
    static constexpr std::int64_t kWindowNs{1'000'000'000};
    static constexpr std::int64_t kStaleNs{2'000'000'000};

    void note(std::int64_t presented_ns) noexcept;
    [[nodiscard]] std::optional<double> reading(std::int64_t now_ns) const noexcept;
    void reset() noexcept;

private:
    std::int64_t window_start_ns_{};
    std::int64_t last_ns_{};
    std::uint32_t window_count_{};
    double fps_{};
};

// Qt rendering/input surface for the dummy display (task 24): presents I420
// frames decoded by the todo-23 helper and normalizes Qt keyboard/D-pad and
// mouse input into the todo-26 input seam. Qt includes live only in this
// adapter directory (architecture_boundary adapter zone).
class ProjectionWidget final : public QWidget, public FrameTarget {
    friend struct ProjectionWidgetTestAccess;

public:
    explicit ProjectionWidget(InputSink& input, protocol::VideoProfile caps,
                              QWidget* parent = nullptr);
    // Records the outcome of a frame still pending (pacing log only).
    ~ProjectionWidget() override;

    void on_frame(const consumer::DecodedFrame& frame) override;
    void enable_gpu_upload(TelemetryWriter& writer,
                           std::function<void(std::string_view code, std::string_view cause)> report_fault);
    void clear_video_frame();
    [[nodiscard]] bool test_pane_ready() const noexcept;
    void set_test_pane_divisor(int divisor);
    void set_content_margins(std::optional<config::ContentMargins::Geometry>);
    // The margin hook's answer to one request. `outcome` is the receiver's
    // token when accepted; `refused` is InvalidArgs (for example a pane below
    // the floor), `failed` any other error, and `dropped` means an earlier
    // request is still pending, so this one was not sent.
    struct MarginReply {
        enum class Status { accepted, refused, failed, dropped };
        Status status{Status::accepted};
        std::string outcome;
    };
    void set_margin_shortcuts(std::function<MarginReply(config::ContentMargins::Geometry)> send);
    // Sends `margins` for the current stream through the margin hook, as the
    // Alt+1/2/3 shortcuts do. Empty without a hook or an active projection.
    std::optional<MarginReply> request_content_margins(config::ScreenInsets margins);
    void enable_test_ui_config(std::function<bool(ipc::TestVideoUiCommand)> send);
    // Alt+D / Alt+N (#221): day or night through the receiver's SetDayNight
    // (night-mode sensor). `send(night)` returns false when the call failed.
    void set_day_night_shortcuts(std::function<bool(bool)> send);
    // As Alt+D / Alt+N. nullopt without a hook (receiver lacks the method).
    std::optional<bool> request_day_night(bool night);
    // --video-path=gpu_zero_copy (docs/gpu-video.md §5): the same video window,
    // sampling the decoder's leased allocations. Without route A's node in this
    // build it reports a fault.
    // `record` gets each telemetry line from any thread, and must stay safe to
    // call for as long as a decode owner holds the presenter.
    void enable_zero_copy(std::function<void(std::string)> record,
                          std::function<void(std::string_view, std::string_view)> report_fault);
    // §9 step 2 for the decode sessions (any thread).
    [[nodiscard]] std::function<void(std::uint64_t)> zero_copy_detach();
    void stop_gpu_upload();
    void on_video_stream(std::uint64_t generation) override;

    // #85 PR 7: opt-in pacing evidence (AA_DISPLAY_PACING_LOG, or this seam).
    // Null records nothing and does no pacing work.
    using PacingLog = diagnostics::RecordFileLog<PresentationPacing::Outcome>;
    void set_pacing_log(std::shared_ptr<PacingLog> log) noexcept;
    void set_input_viewport(std::uint16_t width, std::uint16_t height) { input_width_ = width; input_height_ = height; }

    void set_status(DisplayState state);
    [[nodiscard]] QString status_text() const;
    [[nodiscard]] std::uint64_t frames_painted() const noexcept;

    // Small error presentation seam (stop-recovery reporting): the wiring
    // passes the typed failure line (e.g.
    // "stop_failed: StopProjection failed (transport_io)") and clears it with
    // an empty message after successful recovery. The success-state text is
    // untouched - set_status() keeps owning it.
    void set_error(std::string_view message);
    [[nodiscard]] QString error_text() const;
    // A condition that blocks projection, such as an unavailable saved video
    // profile (#347). It has its own wrapped box above the error bar, so
    // transient feedback in set_error() cannot hide it.
    void set_notice(std::string_view message);
    [[nodiscard]] QString notice_text() const;
    // The notice as painted at the current size: wrapped to the width, with
    // the last line elided only when the pane is too short for all of it.
    [[nodiscard]] QStringList notice_lines() const;
    // Where the notice box and the waiting screen's status pill paint at the
    // current size (#353). The notice reserves a band for the status, so they
    // never overlap; an empty rect means no notice.
    [[nodiscard]] QRect notice_rect() const;
    [[nodiscard]] QRect placeholder_status_rect() const;

    // Test-display controls (task 24 F2): F5 requests projection start and F6
    // requests projection stop through this seam. Null leaves the shortcuts
    // inert. The seam is invoked from the real key path only - it never
    // bypasses the D-Bus contract (the app's wiring calls the contract).
    void set_projection_control(ProjectionControl* control) noexcept;

    // Presentation telemetry goes through this writer so the GUI thread never
    // blocks on stdout. Null keeps the direct stdout write (tests).
    void set_telemetry_writer(TelemetryWriter* writer) noexcept;

    // Local view controls (never forwarded to the input seam): F1 toggles the
    // diagnostics HUD and F11 toggles full screen.
    [[nodiscard]] bool hud_visible() const noexcept;

    // Area the video occupies inside the widget: the largest rect with the
    // negotiated aspect ratio, centered (letterboxed). Equals rect() at the
    // native size; touch positions are mapped from this area into
    // absolute video pixels.
    [[nodiscard]] QRect video_rect() const;
    // GPU path: the part of the frame, normalized, that the upload window
    // (which covers video_rect()) draws, as the raster path draws
    // video_source_rect() there.
    [[nodiscard]] QRectF upload_crop() const;

protected:
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    [[nodiscard]] QRect video_source_rect() const;
    [[nodiscard]] QRect fitted_frame_rect() const;
    void place_upload();
    [[nodiscard]] QRect pane_rect() const;
    void deliver_key(QKeyEvent* event, bool pressed);
    void deliver_touch(QMouseEvent* event, TouchAction action);
    // Ends an in-flight gesture with an "up" at its last position so a lost
    // mouse release never leaves the phone (or this widget) stuck mid-touch.
    void cancel_touch();
    bool handle_control_key(QKeyEvent* event);
    bool handle_view_key(QKeyEvent* event);
    bool handle_margin_shortcut(QKeyEvent* event);
    struct PlaceholderLayout {
        int unit{};
        QFont title_font, body_font, pill_font, footer_font;
        QString pill;
        // Empty rects are not painted (a compact screen drops them).
        QRect title, subtitle, pill_rect, hint, footer;
    };
    [[nodiscard]] PlaceholderLayout placeholder_layout() const;
    [[nodiscard]] int notice_box_height() const;
    void paint_placeholder(QPainter& painter) const;
    void paint_hud(QPainter& painter);
    [[nodiscard]] QString hud_text();
    [[nodiscard]] QRect hud_box(const QString& text) const;
    void paint_hud_box(QPainter& painter, const QString& text, const QRect& box) const;
    void update_upload_hud();
    void paint_error(QPainter& painter) const;
    void paint_notice(QPainter& painter) const;
    [[nodiscard]] int error_bar_height() const;
    void expire_stale_fps();
    void sample_refresh() noexcept;
    void finish_pending_pacing() noexcept;
    // #282: GPU-path (upload and zero-copy) pacing. The observer hands each publication's terminal
    // report to a lock-free ring only while a pacing log is set; the GUI
    // thread drains it on publish, stream/idle changes, the 500 ms HUD timer,
    // teardown, log swap and destruction.
    void drain_upload_pacing() noexcept;
    void update_upload_refresh() noexcept;
    void track_upload_screen(QScreen* screen);
    [[nodiscard]] std::function<void(const PresentationPacing::Outcome&)> upload_pacing_sink();
    void finish_upload_pacing() noexcept;
    void sync_upload_pacing() noexcept;

    InputSink& input_;
    ProjectionControl* control_{nullptr};
    TelemetryWriter* telemetry_writer_{nullptr};
    QWidget* upload_container_{};
    QQuickWindow* upload_window_{};
    quick_video::VideoItem* upload_item_{};
    void create_video_window(); // the Qt Quick window of the GPU paths
    void finish_video_window();
    class UploadHud;
    struct UploadStats;
    UploadHud* upload_hud_{};
    std::shared_ptr<UploadStats> upload_stats_;
    QImage frame_{};
    bool frame_stale_{}; // frame_ is not yet made from pending_
    std::vector<std::uint8_t> pending_{};
    DisplayState state_{DisplayState::unavailable};
    QString status_{QStringLiteral("unavailable")};
    QString error_{};
    QString notice_{};
    std::uint64_t frames_painted_{0};
    std::uint64_t presentations_{};
    std::uint64_t pending_frame_{};
    std::uint64_t pending_timestamp_ns_{};
    bool presentation_pending_{};
    bool hud_visible_{true};
    // Zero-copy path (#490): while pictures flow, the HUD is redrawn with one
    // instead of taking a refresh of its own.
    bool hud_joins_pictures_{};
    bool picture_since_hud_{};
    bool hud_due_{};
    bool touch_active_{false};
    int test_pane_divisor_{1};
    std::function<bool(ipc::TestVideoUiCommand)> send_test_ui_config_;
    std::function<bool(bool)> send_day_night_;
    QSet<int> held_margin_keys_;
    std::optional<config::ContentMargins::Geometry> content_margins_;
    std::function<MarginReply(config::ContentMargins::Geometry)> send_content_margins_;
    std::uint32_t touch_x_{};
    std::uint32_t touch_y_{};
    FpsMeter fps_meter_{};
    PresentationPacing pacing_{};
    UploadPacing upload_pacing_{};
    std::uint64_t upload_reports_lost_seen_{};
    QMetaObject::Connection upload_refresh_connection_{};
    std::shared_ptr<PacingLog> pacing_log_{};
    bool fps_shown_{false};
    QTimer fps_expiry_{};
    std::uint16_t width_{};
    std::uint16_t height_{};
    std::uint8_t fps_cap_{};
    // Input coordinate space stays the viewport registered with the receiver.
    std::uint16_t input_width_{}, input_height_{};
};

// Test seam (#290): barrier-forced race tests hold the GUI-side upload lock
// and attach to the upload window's render-thread signals.
struct ProjectionWidgetTestAccess final {
    [[nodiscard]] static std::unique_lock<std::mutex> lock_upload_stats(ProjectionWidget& widget);
    [[nodiscard]] static QQuickWindow* upload_window(ProjectionWidget& widget) noexcept;
    [[nodiscard]] static quick_video::UploadScene* upload_scene(ProjectionWidget& widget);
};

} // namespace aa::display::qt_adapter
