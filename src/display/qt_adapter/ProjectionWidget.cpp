// SPDX-License-Identifier: GPL-3.0-or-later
#include "ProjectionWidget.hpp"
#include "qt_adapter/VideoItem.hpp"

#include <QColor>
#include <QFont>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QHideEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPen>
#include <QRectF>
#include <QQuickPaintedItem>
#include <QQuickWindow>
#include <QScreen>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>

namespace aa::display::qt_adapter {

namespace {

// Android keycodes (the todo-26 input shape's keycode space) for the keyboard
// and D-pad keys the dummy display normalizes; unmapped Qt keys are dropped.
[[nodiscard]] std::int32_t android_keycode(int qt_key) noexcept {
    switch (qt_key) {
    case Qt::Key_Up: return 19;
    case Qt::Key_Down: return 20;
    case Qt::Key_Left: return 21;
    case Qt::Key_Right: return 22;
    case Qt::Key_Return:
    case Qt::Key_Enter: return 23;
    case Qt::Key_Backspace: return 4;
    case Qt::Key_Escape: return 111;
    case Qt::Key_Space: return 62;
    default: break;
    }
    if (qt_key >= Qt::Key_0 && qt_key <= Qt::Key_9) {
        return 7 + (qt_key - Qt::Key_0);
    }
    if (qt_key >= Qt::Key_A && qt_key <= Qt::Key_Z) {
        return 29 + (qt_key - Qt::Key_A);
    }
    return 0;
}

[[nodiscard]] std::uint8_t clamp_channel(int value) noexcept {
    return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

// I420 (tight) -> RGB32, full-range BT.601 approximation: smoke-render
// quality only, deterministic, no external converter dependency.
[[nodiscard]] QImage i420_to_image(const consumer::DecodedFrame& frame) {
    const auto width = static_cast<int>(frame.width);
    const auto height = static_cast<int>(frame.height);
    const std::size_t y_bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (width <= 0 || height <= 0 || frame.i420.size() < y_bytes + y_bytes / 2) {
        return {};
    }
    const std::uint8_t* y_plane = frame.i420.data();
    const std::uint8_t* u_plane = y_plane + y_bytes;
    const std::uint8_t* v_plane = u_plane + y_bytes / 4;
    QImage image(width, height, QImage::Format_RGB32);
    const int half_width = width / 2;
    for (int row = 0; row < height; ++row) {
        auto* line = reinterpret_cast<QRgb*>(image.scanLine(row));
        for (int column = 0; column < width; ++column) {
            const int y = static_cast<int>(y_plane[static_cast<std::size_t>(row * width + column)]);
            const int u = static_cast<int>(u_plane[static_cast<std::size_t>(
                                      (row / 2) * half_width + column / 2)]) -
                          128;
            const int v = static_cast<int>(v_plane[static_cast<std::size_t>(
                                      (row / 2) * half_width + column / 2)]) -
                          128;
            line[column] = qRgb(clamp_channel(y + ((359 * v) >> 8)),
                                clamp_channel(y - ((88 * u + 183 * v) >> 8)),
                                clamp_channel(y + ((454 * u) >> 8)));
        }
    }
    return image;
}

[[nodiscard]] int ui_unit(int widget_height) noexcept { return std::max(11, widget_height / 45); }

// Greedy word wrap. A word wider than a line is elided on its own line. When
// the text needs more than max_lines, the last kept line is elided.
[[nodiscard]] QStringList wrap_text(const QString& text, const QFontMetrics& metrics, int width, int max_lines) {
    QStringList lines;
    QString current;
    const auto words = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const auto& word : words) {
        const QString candidate = current.isEmpty() ? word : current + QLatin1Char(' ') + word;
        if (metrics.horizontalAdvance(candidate) <= width) {
            current = candidate;
            continue;
        }
        if (!current.isEmpty()) lines.append(current);
        current = metrics.horizontalAdvance(word) <= width ? word : metrics.elidedText(word, Qt::ElideRight, width);
    }
    if (!current.isEmpty()) lines.append(current);
    if (lines.size() > max_lines) {
        QString rest = lines.mid(max_lines - 1).join(QLatin1Char(' '));
        lines = lines.mid(0, max_lines - 1);
        lines.append(metrics.elidedText(rest, Qt::ElideRight, width));
    }
    return lines;
}

[[nodiscard]] QColor state_color(DisplayState state) noexcept {
    switch (state) {
    case DisplayState::unavailable: return {158, 158, 158};
    case DisplayState::idle: return {255, 179, 0};
    case DisplayState::projecting: return {67, 160, 71};
    case DisplayState::stop_failed: return {229, 57, 53};
    }
    return {158, 158, 158};
}

[[nodiscard]] QString state_hint(DisplayState state) {
    switch (state) {
    case DisplayState::unavailable:
        return QStringLiteral("Receiver unavailable on the session bus. Waiting to reconnect…");
    case DisplayState::idle: return QStringLiteral("Press F5 to start projection");
    case DisplayState::projecting: return QStringLiteral("Waiting for video from the phone… (F6 stops)");
    case DisplayState::stop_failed: return QStringLiteral("Stop was not confirmed. Press F6 to retry.");
    }
    return {};
}

[[nodiscard]] std::int64_t steady_now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

void FpsMeter::note(std::int64_t presented_ns) noexcept {
    if (last_ns_ == 0 || presented_ns - last_ns_ >= kStaleNs) {
        window_start_ns_ = presented_ns;
        window_count_ = 0;
        fps_ = 0.0;
    } else {
        ++window_count_;
        const auto elapsed_ns = presented_ns - window_start_ns_;
        if (elapsed_ns >= kWindowNs) {
            fps_ = static_cast<double>(window_count_) * 1e9 / static_cast<double>(elapsed_ns);
            window_start_ns_ = presented_ns;
            window_count_ = 0;
        }
    }
    last_ns_ = presented_ns;
}

std::optional<double> FpsMeter::reading(std::int64_t now_ns) const noexcept {
    if (fps_ <= 0.0 || now_ns - last_ns_ >= kStaleNs) {
        return std::nullopt;
    }
    return fps_;
}

void FpsMeter::reset() noexcept { *this = FpsMeter{}; }

struct ProjectionWidget::UploadStats final {
    mutable std::mutex mutex;
    std::uint64_t painted{};
    FpsMeter meter;
    // #282: while a pacing log is set (`pacing`), the observer hands each
    // publication's terminal report to the GUI thread through this lock-free
    // ring; the GUI thread drains it. No pacing step takes `mutex`, so a
    // render-thread failure never waits on the GUI thread.
    std::atomic<bool> pacing{};
    // #282: the upload window's refresh period (ns, 0: unknown), updated on
    // the GUI thread from its screen/refresh-change signals while pacing is
    // on; a drawn report carries the value seen at the render observation.
    std::atomic<std::int64_t> refresh_ns{};
    UploadReportRing reports;
};

class ProjectionWidget::UploadHud final : public QQuickPaintedItem {
public:
    explicit UploadHud(QQuickItem* parent) : QQuickPaintedItem(parent) {}

    void set_image(QImage image, QPoint pos) {
        image_ = std::move(image);
        setPosition(pos);
        setSize(QSizeF(image_.size()));
        update();
    }

    void paint(QPainter* painter) override { painter->drawImage(0, 0, image_); }

private:
    QImage image_;
};

ProjectionWidget::ProjectionWidget(InputSink& input, protocol::VideoProfile caps, QWidget* parent)
    : QWidget(parent), input_(input), width_(caps.width), height_(caps.height), fps_cap_(caps.fps),
      input_width_(caps.width), input_height_(caps.height) {
    resize(static_cast<int>(caps.width), static_cast<int>(caps.height));
    setMinimumSize(std::max(1, static_cast<int>(caps.width) / 4),
                   std::max(1, static_cast<int>(caps.height) / 4));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::CrossCursor);
    connect(&fps_expiry_, &QTimer::timeout, this, [this] { expire_stale_fps(); });
    // #85 PR 7: opt-in pacing evidence in its own file. Unset: nothing at all.
    if (const char* path = std::getenv("AA_DISPLAY_PACING_LOG"); path != nullptr && *path != '\0') {
        if (auto log = PacingLog::open(path, PresentationPacing::json)) {
            pacing_log_ = std::move(log);
        } else {
            std::fprintf(stderr, "AA_DISPLAY_PACING_LOG: cannot open %s; pacing log disabled\n", path);
        }
    }
    fps_expiry_.start(500);
}

void ProjectionWidget::expire_stale_fps() {
    drain_upload_pacing(); // reports keep reaching the log with no new frames
    if (upload_hud_) {
        hud_due_ = hud_joins_pictures_ && std::exchange(picture_since_hud_, false);
        if (!hud_due_) { update_upload_hud(); }
        return;
    }
    if (fps_shown_ && hud_visible_ && !fps_meter_.reading(steady_now_ns()).has_value()) {
        update();
    }
}

void ProjectionWidget::on_frame(const consumer::DecodedFrame& frame) {
    width_ = frame.width;
    height_ = frame.height;
    fps_cap_ = frame.fps;
    if (upload_item_) {
        place_upload();
        upload_container_->show();
        picture_since_hud_ = true;
        if (std::exchange(hud_due_, false)) { update_upload_hud(); }
        if (!pacing_log_ || (!frame.upload && !frame.gpu)) {
            upload_item_->publish(frame);
            return;
        }
        // The item's mailbox entry; its outcome is written once the scene
        // reports that publication (drain_upload_pacing).
        drain_upload_pacing();
        const auto offered = steady_now_ns();
        const auto publication = upload_item_->publish(frame);
        upload_pacing_.published(publication, frame.frame, frame.timestamp_ns, offered, upload_pacing_sink());
        return;
    }
    pending_ = frame.i420;
    pending_frame_ = frame.frame;
    pending_timestamp_ns_ = frame.timestamp_ns;
    if (pacing_log_) {
        // §12: one pending frame; an undrawn one is superseded here.
        sample_refresh();
        if (const auto replaced = pacing_.offer(frame.frame, frame.timestamp_ns, steady_now_ns())) {
            static_cast<void>(pacing_log_->push(*replaced));
        }
    }
    presentation_pending_ = true;
    frame_ = QImage{};
    update();
}

void ProjectionWidget::create_video_window() {
    upload_stats_ = std::make_shared<UploadStats>();
    upload_window_ = new QQuickWindow;
    upload_window_->setColor(Qt::black);
    upload_window_->installEventFilter(this);
    upload_item_ = new quick_video::VideoItem(upload_window_->contentItem());
    upload_item_->setSize(QSizeF(upload_window_->size()));
    upload_hud_ = new UploadHud(upload_window_->contentItem());
    upload_hud_->setZ(1);
}

void ProjectionWidget::finish_video_window() {
    upload_container_ = QWidget::createWindowContainer(upload_window_, this);
    upload_item_->set_upload_host_visible(isVisible() && !isMinimized());
    upload_container_->setFocusPolicy(Qt::StrongFocus);
    place_upload();
    QObject::connect(upload_window_, &QWindow::screenChanged, this,
        [this](QScreen* screen) { track_upload_screen(screen); });
    track_upload_screen(upload_window_->screen());
    sync_upload_pacing();
    update_upload_hud();
}

void ProjectionWidget::enable_gpu_upload(
    TelemetryWriter& writer, std::function<void(std::string_view, std::string_view)> report_fault) {
    using quick_video::UploadEvent;
    using Stage = UploadEvent::Stage;
    create_video_window();
    upload_item_->enable_upload([&writer, stats = upload_stats_, report_fault](const UploadEvent& event) {
        if (stats->pacing.load(std::memory_order_relaxed)) {
            // #282: hand a publication's terminal disposition to the GUI
            // thread. Any thread; lock-free and never waits.
            std::optional<UploadPacing::Report> report;
            const auto observed = static_cast<std::int64_t>(event.observed_ns);
            switch (event.stage) {
            case Stage::queued:
                report = UploadPacing::Report{event.publication, UploadPacing::Fate::drawn,
                    static_cast<std::int64_t>(event.drawn_ns ? event.drawn_ns : event.observed_ns), 0, 0, 0,
                    stats->refresh_ns.load(std::memory_order_acquire)};
                break;
            case Stage::superseded:
                report = UploadPacing::Report{event.publication, UploadPacing::Fate::superseded, observed,
                                              event.by_frame, event.by_timestamp_ns, event.by_publication};
                break;
            case Stage::hidden:
            case Stage::dropped:
            case Stage::failed:
                report = UploadPacing::Report{event.publication, UploadPacing::Fate::dropped, observed, 0, 0};
                break;
            case Stage::fence_seen:
            case Stage::quarantined:
            case Stage::fault: break;
            }
            if (report && report->publication != 0) {
                if (report->at_ns == 0) { report->at_ns = steady_now_ns(); }
                static_cast<void>(stats->reports.push(*report));
            }
        }
        if (event.stage == Stage::fault) {
            report_fault("restart_required", event.reason);
            return;
        }
        const auto& frame = event.frame;
        const auto& info = *frame.upload;
        const char* name = "video_upload_disposition";
        const char* disposition = "";
        switch (event.stage) {
        case Stage::queued: name = "video_presented"; break;
        case Stage::fence_seen: name = "video_fence_seen"; break;
        case Stage::superseded: disposition = "superseded"; break;
        case Stage::dropped: disposition = "dropped"; break;
        case Stage::hidden: disposition = "hidden"; break;
        case Stage::failed: disposition = "failed"; break;
        case Stage::quarantined: name = "video_upload_quarantine"; break;
        case Stage::fault: break;
        }
        std::string line = "{\"event\":\"" + std::string(name) + "\",\"frame\":" + std::to_string(frame.frame) +
            ",\"sequence\":" + std::to_string(frame.sequence) +
            ",\"stream_id\":" + std::to_string(info.stream_id) +
            ",\"capture_generation\":" + std::to_string(info.stream_id) +
            ",\"scheduled_ns\":" + std::to_string(frame.timestamp_ns) +
            ",\"submitted_ns\":" + std::to_string(info.submitted_ns) +
            ",\"decoded_ns\":" + std::to_string(info.decoded_ns) +
            ",\"cpu_copies\":" + std::to_string(info.cpu_copies) +
            ",\"cpu_copied_bytes\":" + std::to_string(info.cpu_copied_bytes) +
            ",\"gl_uploads\":" + std::to_string(event.gl_uploads) +
            ",\"matrix_unspecified\":" + (info.matrix == consumer::YuvMatrix::unspecified ? "true" : "false") +
            ",\"range_unspecified\":" + (info.range == consumer::YuvRange::unspecified ? "true" : "false");
        if (event.drawn_ns) {
            line += ",\"drawn_ns\":" + std::to_string(event.drawn_ns);
        }
        if (event.stage == Stage::queued) {
            const std::lock_guard lock(stats->mutex);
            stats->meter.note(static_cast<std::int64_t>(event.observed_ns));
            line += ",\"queued_ns\":" + std::to_string(event.observed_ns) +
                ",\"completed_ns\":" + std::to_string(event.observed_ns) +
                ",\"count\":" + std::to_string(++stats->painted);
        } else if (event.stage == Stage::fence_seen) {
            line += ",\"fence_seen_ns\":" + std::to_string(event.observed_ns);
            if (event.observations_lost) {
                line += ",\"observations_lost\":" + std::to_string(event.observations_lost);
            }
        } else if (event.stage == Stage::quarantined) {
            line += ",\"lease_dropped_unfenced\":1,\"buffers_quarantined\":1";
        } else {
            line += ",\"disposition\":\"" + std::string(disposition) + "\"";
        }
        if (event.reason) {
            line += ",\"cause\":\"" + std::string(event.reason) + "\"";
        }
        static_cast<void>(writer.enqueue(line + "}"));
    });
    QObject::connect(upload_window_, &QQuickWindow::sceneGraphError, this,
        [report_fault](QQuickWindow::SceneGraphError, const QString&) {
            report_fault("opengl_rhi_unavailable", "gpu_upload requires the OpenGL RHI");
        });
    finish_video_window();
}

void ProjectionWidget::enable_zero_copy(
    std::function<void(std::string)> record, std::function<void(std::string_view, std::string_view)> report_fault) {
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    using gpu_import::PresenterEvent;
    create_video_window();
    hud_joins_pictures_ = true;
    upload_item_->enable_zero_copy(
        [record = std::move(record), stats = upload_stats_](const PresenterEvent& event) {
            // §11: one video_presented per picture drawn and queued; every
            // other picture has a disposition. Any thread; never blocks.
            const auto& picture = event.picture;
            const bool queued = event.stage == PresenterEvent::Stage::queued;
            if (stats->pacing.load(std::memory_order_relaxed) && event.publication != 0) {
                // §12: the publication's terminal disposition, handed to the
                // GUI thread as on the upload path. Lock-free.
                UploadPacing::Report report{event.publication, UploadPacing::Fate::dropped,
                                            static_cast<std::int64_t>(event.observed_ns)};
                if (queued) {
                    report.fate = UploadPacing::Fate::drawn;
                    if (event.drawn_ns) { report.at_ns = static_cast<std::int64_t>(event.drawn_ns); }
                    report.refresh_ns = stats->refresh_ns.load(std::memory_order_acquire);
                } else if (event.stage == PresenterEvent::Stage::superseded) {
                    report.fate = UploadPacing::Fate::superseded;
                    report.by_frame = event.by_frame;
                    report.by_timestamp_ns = event.by_timestamp_ns;
                    report.by_publication = event.by_publication;
                }
                static_cast<void>(stats->reports.push(report));
            }
            std::string line = std::string{"{\"event\":\""} +
                (queued ? "video_presented" : "video_zero_copy_disposition") +
                "\",\"frame\":" + std::to_string(picture.frame) +
                ",\"sequence\":" + std::to_string(picture.sequence) +
                ",\"stream_id\":" + std::to_string(picture.stream_id) +
                ",\"capture_generation\":" + std::to_string(picture.capture_generation) +
                ",\"scheduled_ns\":" + std::to_string(picture.timestamp_ns) +
                ",\"submitted_ns\":" + std::to_string(picture.submitted_ns) +
                ",\"decoded_ns\":" + std::to_string(picture.decoded_ns) +
                ",\"cpu_copies\":0,\"cpu_copied_bytes\":0,\"gl_uploads\":0";
            if (event.drawn_ns) {
                line += ",\"drawn_ns\":" + std::to_string(event.drawn_ns);
            }
            if (queued) {
                const std::lock_guard lock(stats->mutex);
                stats->meter.note(static_cast<std::int64_t>(event.observed_ns));
                line += ",\"queued_ns\":" + std::to_string(event.observed_ns) +
                    ",\"completed_ns\":" + std::to_string(event.observed_ns) +
                    ",\"count\":" + std::to_string(++stats->painted);
            } else {
                const char* disposition = event.stage == PresenterEvent::Stage::superseded ? "superseded"
                    : event.stage == PresenterEvent::Stage::hidden ? "hidden"
                    : event.stage == PresenterEvent::Stage::dropped ? "dropped" : "failed";
                line += ",\"disposition\":\"" + std::string(disposition) + "\"";
            }
            if (event.reason) {
                line += ",\"cause\":\"" + std::string(event.reason) + "\"";
            }
            record(line + "}");
        },
        [report_fault](std::string_view cause) { report_fault("restart_required", cause); });
    QObject::connect(upload_window_, &QQuickWindow::sceneGraphError, this,
        [report_fault](QQuickWindow::SceneGraphError, const QString&) {
            report_fault("opengl_rhi_unavailable", "gpu_zero_copy requires the OpenGL ES RHI");
        });
    finish_video_window();
#else
    static_cast<void>(record);
    report_fault("channel_unsupported_capability", "gpu_zero_copy: not_built");
#endif
}

std::function<void(std::uint64_t)> ProjectionWidget::zero_copy_detach() {
#ifdef AA_QUICK_VIDEO_ZERO_COPY
    if (upload_item_) {
        if (auto scene = upload_item_->zero_copy_scene()) {
            return [scene](std::uint64_t generation) { scene->presenter().detach(generation); };
        }
    }
#endif
    return {};
}

void ProjectionWidget::clear_video_frame() {
    if (upload_item_) { upload_item_->clear_upload(); }
    pending_.clear();
    frame_ = QImage{};
    presentation_pending_ = false;
    update();
}

void ProjectionWidget::stop_gpu_upload() {
    if (!upload_container_) { return; }
    {
        const auto teardown = upload_item_->begin_upload_teardown();
#ifdef AA_QUICK_VIDEO_ZERO_COPY
        // Deleting the window waits for the render thread (§9).
        const auto zero_copy_teardown = upload_item_->begin_zero_copy_teardown();
#endif
        upload_item_->clear_upload();
        delete upload_container_;
        upload_container_ = nullptr;
        upload_item_ = nullptr;
        upload_hud_ = nullptr;
        upload_window_ = nullptr;
        QObject::disconnect(upload_refresh_connection_);
    }
    // The scene graph is gone: every report it made is in the ring. Write
    // them, then end anything still unreported as discarded.
    finish_upload_pacing();
}

bool ProjectionWidget::event(QEvent* event) {
    const bool handled = QWidget::event(event);
    if (upload_item_ && (event->type() == QEvent::Show || event->type() == QEvent::Hide ||
                         event->type() == QEvent::WindowStateChange)) {
        // A native child can retain its own visible state while the widget is minimized.
        upload_item_->set_upload_host_visible(
            event->type() != QEvent::Hide && isVisible() && !isMinimized());
    }
    return handled;
}

bool ProjectionWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == upload_window_ && upload_container_) {
        switch (event->type()) {
        case QEvent::KeyPress: keyPressEvent(static_cast<QKeyEvent*>(event)); return true;
        case QEvent::KeyRelease: keyReleaseEvent(static_cast<QKeyEvent*>(event)); return true;
        case QEvent::FocusOut: cancel_touch(); break;
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonRelease:
        case QEvent::MouseMove: {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            QMouseEvent mapped(event->type(),
                mouse->position() + QPointF(upload_container_->pos()), mouse->globalPosition(),
                mouse->button(), mouse->buttons(), mouse->modifiers(), mouse->pointingDevice());
            if (event->type() == QEvent::MouseButtonPress) { mousePressEvent(&mapped); }
            else if (event->type() == QEvent::MouseButtonRelease) { mouseReleaseEvent(&mapped); }
            else { mouseMoveEvent(&mapped); }
            return true;
        }
        default: break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ProjectionWidget::resizeEvent(QResizeEvent* event) {
    if (upload_container_) {
        place_upload();
        update_upload_hud();
    }
    QWidget::resizeEvent(event);
}

void ProjectionWidget::set_status(DisplayState state) {
    state_ = state;
    const auto text = to_string(state);
    status_ = QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
    if (state != DisplayState::projecting) {
        cancel_touch();
    }
    if (state == DisplayState::idle || state == DisplayState::unavailable) {
        test_pane_divisor_ = 1;
        content_margins_.reset();
        if (upload_item_) {
            upload_item_->clear_upload();
            upload_container_->hide();
            const std::lock_guard lock(upload_stats_->mutex);
            upload_stats_->meter.reset();
        }
        pending_.clear();
        frame_ = QImage{};
        if (pacing_log_) {
            finish_pending_pacing();
            pacing_.forget_phase();
            if (upload_stats_) {
                drain_upload_pacing();
                upload_pacing_.forget_phase(steady_now_ns());
            }
        }
        presentation_pending_ = false;
        fps_meter_.reset();
    }
    if (isWindow()) {
        setWindowTitle(QStringLiteral("Android Auto dummy display (test only) - %1").arg(status_));
    }
    update();
}

void ProjectionWidget::set_error(std::string_view message) {
    error_ = QString::fromUtf8(message.data(), static_cast<qsizetype>(message.size()));
    update();
}

QString ProjectionWidget::error_text() const { return error_; }

void ProjectionWidget::set_notice(std::string_view message) {
    notice_ = QString::fromUtf8(message.data(), static_cast<qsizetype>(message.size()));
    update();
}

QString ProjectionWidget::notice_text() const { return notice_; }

int ProjectionWidget::error_bar_height() const {
    if (error_.isEmpty()) return 0;
    const int unit = ui_unit(height());
    QFont error_font = font();
    error_font.setPixelSize(unit);
    return QFontMetrics(error_font).height() + unit;
}

QStringList ProjectionWidget::notice_lines() const {
    if (notice_.isEmpty()) return {};
    const int unit = ui_unit(height());
    QFont notice_font = font();
    notice_font.setPixelSize(unit);
    const QFontMetrics metrics(notice_font);
    const int text_width = std::max(1, width() - 2 * unit);
    int available = height() - error_bar_height() - unit;
    // On the waiting screen, keep a band above the notice for the projection
    // status (#353).
    if (frame_.isNull()) {
        QFont pill_font = font();
        pill_font.setPixelSize(unit);
        pill_font.setBold(true);
        available -= QFontMetrics(pill_font).height() + unit * 2;
    }
    const int max_lines = std::max(1, available / std::max(1, metrics.height()));
    return wrap_text(notice_, metrics, text_width, max_lines);
}

void ProjectionWidget::set_telemetry_writer(TelemetryWriter* writer) noexcept {
    telemetry_writer_ = writer;
}

void ProjectionWidget::set_projection_control(ProjectionControl* control) noexcept {
    control_ = control;
}

QString ProjectionWidget::status_text() const { return status_; }

std::uint64_t ProjectionWidget::frames_painted() const noexcept {
    if (upload_stats_) {
        const std::lock_guard lock(upload_stats_->mutex);
        return upload_stats_->painted;
    }
    return frames_painted_;
}

bool ProjectionWidget::hud_visible() const noexcept { return hud_visible_; }

bool ProjectionWidget::test_pane_ready() const noexcept {
    return state_ == DisplayState::projecting && !upload_item_ && width_ != 0 && height_ != 0
        && width_ == input_width_ && height_ == input_height_;
}

void ProjectionWidget::set_test_pane_divisor(int divisor) {
    cancel_touch();
    test_pane_divisor_ = divisor;
    place_upload();
    update();
}

void ProjectionWidget::set_content_margins(std::optional<config::ContentMargins::Geometry> geometry) {
    if (geometry) {
        config::Screen screen;
        screen.margins = geometry->margins;
        if (!config::invalid_screen_field(screen, geometry->extent.width, geometry->extent.height).empty()) {
            return;
        }
    }
    if (content_margins_ == geometry) return;
    cancel_touch();
    content_margins_ = geometry;
    place_upload();
    update();
}

QRect ProjectionWidget::video_source_rect() const {
    if (content_margins_ && content_margins_->extent == config::ScreenExtent{width_, height_}) {
        const auto [top, bottom, left, right] = content_margins_->margins;
        return QRect(0, 0, width_, height_).adjusted(static_cast<int>(left), static_cast<int>(top),
                                                    -static_cast<int>(right), -static_cast<int>(bottom));
    }
    const int drawable = test_pane_ready() ? width_ / test_pane_divisor_ : width_;
    return {width_ - drawable, 0, drawable, height_};
}

QRect ProjectionWidget::fitted_frame_rect() const {
    if (width_ == 0 || height_ == 0) return rect();
    const QSize fitted = QSize(width_, height_).scaled(size(), Qt::KeepAspectRatio);
    return {QPoint((width() - fitted.width()) / 2, (height() - fitted.height()) / 2), fitted};
}

QRect ProjectionWidget::pane_rect() const {
    const auto area = fitted_frame_rect();
    if (width_ == 0 || height_ == 0) return area;
    const auto source = video_source_rect();
    const int left = source.left() * area.width() / width_;
    const int top = source.top() * area.height() / height_;
    const int right = (source.right() + 1) * area.width() / width_;
    const int bottom = (source.bottom() + 1) * area.height() / height_;
    return {area.left() + left, area.top() + top, right - left, bottom - top};
}

QRect ProjectionWidget::video_rect() const {
    // Both paths show only the pane, the same widget pixels touch maps to
    // (content and stream margins alike, review of #351). Both scale the
    // pane's source rectangle onto it: drawImage on the raster path, the
    // upload crop on the GPU path.
    return pane_rect();
}

QRectF ProjectionWidget::upload_crop() const {
    if (width_ == 0 || height_ == 0) return {0, 0, 1, 1};
    const auto source = video_source_rect();
    return {static_cast<double>(source.x()) / width_, static_cast<double>(source.y()) / height_,
            static_cast<double>(source.width()) / width_, static_cast<double>(source.height()) / height_};
}

void ProjectionWidget::place_upload() {
    if (!upload_container_ || !upload_item_) return;
    const auto pane = pane_rect();
    upload_container_->setGeometry(pane);
    upload_item_->setPosition(QPointF(0, 0));
    upload_item_->setSize(QSizeF(pane.size()));
    upload_item_->set_source_crop(upload_crop());
}

void ProjectionWidget::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    if (frame_.isNull() && !pending_.empty()) {
        consumer::DecodedFrame frame{};
        frame.width = width_;
        frame.height = height_;
        frame.i420 = pending_;
        frame_ = i420_to_image(frame);
    }
    if (frame_.isNull()) {
        paint_placeholder(painter);
    } else {
        const QRect area = video_rect();
        if (area != rect()) {
            painter.fillRect(rect(), Qt::black);
        }
        painter.drawImage(area, frame_, video_source_rect());
        ++frames_painted_;
        if (hud_visible_) {
            paint_hud(painter);
        }
    }
    if (!notice_.isEmpty()) {
        paint_notice(painter);
    }
    if (!error_.isEmpty()) {
        paint_error(painter);
    }
    painter.end();
    if (!frame_.isNull() && presentation_pending_) {
        const auto completed = steady_now_ns();
        fps_meter_.note(completed);
        ++presentations_;
        std::string line = "{\"event\":\"video_presented\",\"frame\":" +
                           std::to_string(pending_frame_) + ",\"scheduled_ns\":" +
                           std::to_string(pending_timestamp_ns_) + ",\"completed_ns\":" +
                           std::to_string(completed) + ",\"count\":" +
                           std::to_string(presentations_) + "}\n";
        if (telemetry_writer_ == nullptr) {
            std::fputs(line.c_str(), stdout);
            std::fflush(stdout);
        } else {
            // A rejected event is counted by the writer (undelivered); nothing
            // is written here, so painting never waits on a stream.
            static_cast<void>(telemetry_writer_->enqueue(std::move(line)));
        }
        presentation_pending_ = false;
        if (pacing_log_) {
            sample_refresh(); // the period in effect for this paint
            if (const auto drawn = pacing_.pass(completed)) { static_cast<void>(pacing_log_->push(*drawn)); }
        }
    }
}

void ProjectionWidget::sample_refresh() noexcept {
    const QScreen* shown_on = screen();
    pacing_.set_refresh_ns(shown_on != nullptr && shown_on->refreshRate() > 1.0
        ? std::optional<std::int64_t>{static_cast<std::int64_t>(1e9 / shown_on->refreshRate())}
        : std::nullopt);
}

void ProjectionWidget::on_video_stream(std::uint64_t generation) {
    // A frame already pending stays the widget's and keeps its generation;
    // the presenter's phase is unknown across the boundary.
    pacing_.set_generation(generation);
    pacing_.forget_phase();
    upload_pacing_.set_generation(generation);
    if (pacing_log_ && upload_stats_) {
        drain_upload_pacing();
        upload_pacing_.forget_phase(steady_now_ns());
    }
}

void ProjectionWidget::set_pacing_log(std::shared_ptr<PacingLog> log) noexcept {
    // A frame offered into the old log ends there.
    if (pacing_log_ && log != pacing_log_) {
        finish_pending_pacing();
        finish_upload_pacing();
    }
    pacing_log_ = std::move(log);
    sync_upload_pacing();
}

void ProjectionWidget::sync_upload_pacing() noexcept {
    if (!upload_stats_) { return; }
    update_upload_refresh();
    if (upload_item_) { upload_item_->set_upload_pacing(pacing_log_ != nullptr); }
    upload_stats_->pacing.store(pacing_log_ != nullptr, std::memory_order_relaxed);
}

// GUI thread, on the upload window's screen or refresh change (and when
// pacing starts): the new period is recorded with the time it was seen,
// before the render side can carry it, so a draw never pairs the new rate
// with an older time (a disagreement makes that outcome's rate unknown).
void ProjectionWidget::update_upload_refresh() noexcept {
    if (!pacing_log_ || !upload_stats_) { return; }
    const QScreen* shown_on = upload_window_ ? upload_window_->screen() : nullptr;
    const std::int64_t period = shown_on != nullptr && shown_on->refreshRate() > 1.0
        ? static_cast<std::int64_t>(1e9 / shown_on->refreshRate()) : 0;
    const auto seen = steady_now_ns();
    upload_pacing_.set_refresh_ns(period ? std::optional<std::int64_t>{period} : std::nullopt, seen);
    upload_stats_->refresh_ns.store(period, std::memory_order_release);
}

void ProjectionWidget::track_upload_screen(QScreen* screen) {
    QObject::disconnect(upload_refresh_connection_);
    if (screen) {
        upload_refresh_connection_ = QObject::connect(screen, &QScreen::refreshRateChanged, this,
            [this](qreal) { update_upload_refresh(); });
    }
    update_upload_refresh();
}

std::function<void(const PresentationPacing::Outcome&)> ProjectionWidget::upload_pacing_sink() {
    return [log = pacing_log_.get()](const PresentationPacing::Outcome& outcome) {
        static_cast<void>(log->push(outcome));
    };
}

// GUI thread: write every report the scene has made so far, in publish order.
// Reports from before a log swap only match publications that are already
// ended there, so they are ignored.
void ProjectionWidget::drain_upload_pacing() noexcept {
    if (!pacing_log_ || !upload_stats_) { return; }
    const auto sink = upload_pacing_sink();
    while (const auto report = upload_stats_->reports.pop()) { upload_pacing_.reported(*report, sink); }
    // Reports lost in a full handoff ring and publications a full window
    // ended unresolved: the log's footer must not claim completeness.
    const auto ring_lost = upload_stats_->reports.dropped();
    const auto lost = (ring_lost - upload_reports_lost_seen_) + upload_pacing_.take_evicted();
    upload_reports_lost_seen_ = ring_lost;
    if (lost != 0) { pacing_log_->count_lost(lost); }
}

// Publications that will not be reported into this log any more (teardown,
// log swap, the widget is destroyed): reports already made are written, the
// rest end as `discarded`.
void ProjectionWidget::finish_upload_pacing() noexcept {
    if (!pacing_log_) { return; }
    drain_upload_pacing();
    upload_pacing_.finish(steady_now_ns(), upload_pacing_sink());
}

// The widget's pending frame will never be painted (idle, the log is
// replaced, or the widget is destroyed): its one outcome is `discarded`.
void ProjectionWidget::finish_pending_pacing() noexcept {
    if (pacing_log_ && presentation_pending_) {
        if (const auto dropped = pacing_.discard(steady_now_ns())) {
            static_cast<void>(pacing_log_->push(*dropped));
        }
    }
}

ProjectionWidget::~ProjectionWidget() {
    // As tools/dummy-display/main.cpp: the upload scene goes first, while the
    // observer and the log are alive, so a frame it drew is reported before
    // anything unreported is ended (stop_gpu_upload finishes upload pacing).
    stop_gpu_upload();
    finish_pending_pacing();
    finish_upload_pacing();
    if (upload_stats_) { upload_stats_->pacing.store(false, std::memory_order_relaxed); }
}

ProjectionWidget::PlaceholderLayout ProjectionWidget::placeholder_layout() const {
    PlaceholderLayout layout;
    // With a notice, the waiting screen lays out over the whole widget, as the
    // notice does: a cropped pane can sit anywhere, even under it (#353).
    const QRect area = notice_.isEmpty() ? video_rect() : rect();
    const int unit = ui_unit(area.height());
    layout.unit = unit;
    layout.title_font = font();
    layout.title_font.setPixelSize(unit * 3);
    layout.title_font.setBold(true);
    layout.body_font = font();
    layout.body_font.setPixelSize(unit);
    layout.pill_font = font();
    layout.pill_font.setPixelSize(unit);
    layout.pill_font.setBold(true);
    layout.pill_font.setLetterSpacing(QFont::PercentageSpacing, 110);
    layout.footer_font = font();
    layout.footer_font.setPixelSize(std::max(10, unit * 4 / 5));
    layout.pill = status_.toUpper().replace(QLatin1Char('_'), QLatin1Char(' '));

    const QFontMetrics title_metrics(layout.title_font);
    const QFontMetrics body_metrics(layout.body_font);
    const QFontMetrics pill_metrics(layout.pill_font);
    const QFontMetrics footer_metrics(layout.footer_font);
    const int pill_height = pill_metrics.height() + unit;
    const int pill_width = pill_metrics.horizontalAdvance(layout.pill) + unit * 3;
    const int total = title_metrics.height() + unit / 2 + body_metrics.height() + unit * 2 +
                      pill_height + unit + body_metrics.height();

    // A blocking notice keeps its own band at the bottom (#353): the screen
    // lays out above it, compacted to the projection status when short.
    QRect content = area;
    const int notice_top = height() - error_bar_height() - notice_box_height();
    const bool blocked = !notice_.isEmpty();
    if (blocked) content.setBottom(std::min(content.bottom(), notice_top - 1));
    const int footer_band = footer_metrics.height() + unit * 2;
    const bool compact = blocked && content.height() < total + footer_band;
    const auto centred = [&](int y, int width, int height) {
        return QRect(content.center().x() - width / 2, y, width, height);
    };
    if (compact) {
        int y = content.top() + std::max(0, (content.height() - pill_height) / 2);
        if (content.height() >= pill_height + unit + body_metrics.height()) {
            y = content.top() + (content.height() - pill_height - unit - body_metrics.height()) / 2;
            layout.hint = QRect(content.left() + unit, y + pill_height + unit, content.width() - unit * 2,
                                body_metrics.height());
        }
        layout.pill_rect = centred(y, std::min(pill_width, content.width()), pill_height);
        return layout;
    }
    const QRect column = blocked ? content.adjusted(0, 0, 0, -footer_band) : area;
    int y = column.center().y() - total / 2;
    layout.title = QRect(content.left(), y, content.width(), title_metrics.height());
    y += title_metrics.height() + unit / 2;
    layout.subtitle = QRect(content.left(), y, content.width(), body_metrics.height());
    y += body_metrics.height() + unit * 2;
    layout.pill_rect = centred(y, pill_width, pill_height);
    y += pill_height + unit;
    layout.hint = QRect(content.left() + unit, y, content.width() - unit * 2, body_metrics.height());
    layout.footer = content.adjusted(unit, unit, -unit, -unit);
    return layout;
}

QRect ProjectionWidget::placeholder_status_rect() const { return placeholder_layout().pill_rect; }

void ProjectionWidget::paint_placeholder(QPainter& painter) const {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::TextAntialiasing);
    painter.fillRect(rect(), QColor(12, 13, 15));
    const QRect area = video_rect();
    painter.fillRect(area, QColor(24, 26, 30));
    const auto layout = placeholder_layout();
    const int unit = layout.unit;

    if (!layout.title.isEmpty()) {
        painter.setFont(layout.title_font);
        painter.setPen(QColor(240, 242, 245));
        painter.drawText(layout.title, Qt::AlignCenter, QStringLiteral("Android Auto"));
        painter.setFont(layout.body_font);
        painter.setPen(QColor(154, 160, 166));
        painter.drawText(layout.subtitle, Qt::AlignCenter,
                         QStringLiteral("Dummy projection display · test consumer only"));
    }

    const QColor accent = state_color(state_);
    const QRect& pill_rect = layout.pill_rect;
    QColor pill_fill = accent;
    pill_fill.setAlpha(48);
    painter.setPen(QPen(accent, 1.5));
    painter.setBrush(pill_fill);
    painter.drawRoundedRect(pill_rect, pill_rect.height() / 2.0, pill_rect.height() / 2.0);
    painter.setFont(layout.pill_font);
    painter.setPen(accent.lighter(130));
    painter.drawText(pill_rect, Qt::AlignCenter,
                     QFontMetrics(layout.pill_font).elidedText(layout.pill, Qt::ElideRight,
                                                               std::max(1, pill_rect.width() - unit)));

    if (!layout.hint.isEmpty()) {
        painter.setFont(layout.body_font);
        painter.setPen(QColor(208, 212, 217));
        const QFontMetrics body_metrics(layout.body_font);
        painter.drawText(layout.hint, Qt::AlignCenter,
                         body_metrics.elidedText(state_hint(state_), Qt::ElideRight, layout.hint.width()));
    }

    if (!layout.footer.isEmpty()) {
        painter.setFont(layout.footer_font);
        painter.setPen(QColor(128, 134, 139));
        const QString footer =
            QStringLiteral("F5 start  ·  F6 stop  ·  F1 HUD  ·  F11 full screen        %1×%2 @ %3 fps")
                .arg(static_cast<int>(width_))
                .arg(static_cast<int>(height_))
                .arg(static_cast<int>(fps_cap_));
        painter.drawText(layout.footer, Qt::AlignHCenter | Qt::AlignBottom, footer);
    }
    painter.restore();
}

QString ProjectionWidget::hud_text() {
    const auto now = steady_now_ns();
    auto fps = fps_meter_.reading(now);
    auto count = frames_painted_;
    if (upload_stats_) {
        const std::lock_guard lock(upload_stats_->mutex);
        fps = upload_stats_->meter.reading(now);
        count = upload_stats_->painted;
    }
    fps_shown_ = fps.has_value();
    const QString fps_text = fps ? QString::number(*fps, 'f', 1) : QStringLiteral("--");
    return QStringLiteral("%1   %2 fps   %3×%4   painted %5")
        .arg(status_).arg(fps_text).arg(width_).arg(height_).arg(static_cast<qulonglong>(count));
}

QRect ProjectionWidget::hud_box(const QString& text) const {
    const QRect area = video_rect();
    const int unit = ui_unit(area.height());
    QFont hud_font = font();
    hud_font.setPixelSize(unit);
    const QFontMetrics metrics(hud_font);
    const int pad = unit / 2;
    const int dot = unit * 2 / 3;
    return {area.left() + pad, area.top() + pad,
            pad * 3 + dot + metrics.horizontalAdvance(text), metrics.height() + pad};
}

void ProjectionWidget::paint_hud(QPainter& painter) {
    const auto text = hud_text();
    paint_hud_box(painter, text, hud_box(text));
}

void ProjectionWidget::update_upload_hud() {
    if (!upload_hud_) { return; }
    upload_hud_->setVisible(hud_visible_);
    if (!hud_visible_) { return; }
    const auto text = hud_text();
    const auto box = hud_box(text);
    QImage image(box.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    paint_hud_box(painter, text, QRect(QPoint(), box.size()));
    painter.end();
    upload_hud_->set_image(std::move(image), box.topLeft() - video_rect().topLeft());
}

void ProjectionWidget::paint_hud_box(QPainter& painter, const QString& text, const QRect& box) const {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    const int unit = ui_unit(video_rect().height());
    const int pad = unit / 2;
    const int dot = unit * 2 / 3;
    QFont hud_font = font();
    hud_font.setPixelSize(unit);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, 160));
    painter.drawRoundedRect(box, pad, pad);
    painter.setBrush(state_color(state_));
    painter.drawEllipse(QRect(box.left() + pad, box.center().y() - dot / 2, dot, dot));
    painter.setFont(hud_font);
    painter.setPen(Qt::white);
    painter.drawText(box.adjusted(pad * 2 + dot, 0, -pad, 0), Qt::AlignLeft | Qt::AlignVCenter,
                     text);
    painter.restore();
}

int ProjectionWidget::notice_box_height() const {
    const auto lines = notice_lines();
    if (lines.isEmpty()) return 0;
    QFont notice_font = font();
    notice_font.setPixelSize(ui_unit(height()));
    return static_cast<int>(lines.size()) * QFontMetrics(notice_font).height() + ui_unit(height());
}

QRect ProjectionWidget::notice_rect() const {
    const int box_height = notice_box_height();
    if (box_height == 0) return {};
    return {0, height() - error_bar_height() - box_height, width(), box_height};
}

void ProjectionWidget::paint_notice(QPainter& painter) const {
    const auto lines = notice_lines();
    if (lines.isEmpty()) return;
    painter.save();
    const int unit = ui_unit(height());
    QFont notice_font = font();
    notice_font.setPixelSize(unit);
    const QFontMetrics metrics(notice_font);
    const int box_height = static_cast<int>(lines.size()) * metrics.height() + unit;
    const QRect box(0, height() - error_bar_height() - box_height, width(), box_height);
    painter.fillRect(box, QColor(230, 81, 0, 235));
    painter.setFont(notice_font);
    painter.setPen(Qt::white);
    int y = box.top() + unit / 2;
    for (const auto& line : lines) {
        painter.drawText(QRect(unit, y, box.width() - 2 * unit, metrics.height()),
                         Qt::AlignLeft | Qt::AlignVCenter, line);
        y += metrics.height();
    }
    painter.restore();
}

void ProjectionWidget::paint_error(QPainter& painter) const {
    painter.save();
    const int unit = ui_unit(height());
    QFont error_font = font();
    error_font.setPixelSize(unit);
    const QFontMetrics metrics(error_font);
    const int bar_height = metrics.height() + unit;
    const QRect bar(0, height() - bar_height, width(), bar_height);
    painter.fillRect(bar, QColor(183, 28, 28, 225));
    painter.setFont(error_font);
    painter.setPen(Qt::white);
    const QRect text_rect = bar.adjusted(unit, 0, -unit, 0);
    painter.drawText(text_rect, Qt::AlignLeft | Qt::AlignVCenter,
                     metrics.elidedText(error_, Qt::ElideRight, text_rect.width()));
    painter.restore();
}

bool ProjectionWidget::handle_view_key(QKeyEvent* event) {
    const int key = event->key();
    if (key != Qt::Key_F1 && key != Qt::Key_F11) {
        return false;
    }
    if (event->type() == QEvent::KeyPress && !event->isAutoRepeat()) {
        if (key == Qt::Key_F1) {
            hud_visible_ = !hud_visible_;
            update_upload_hud();
            update();
        } else if (isWindow()) {
            if (isFullScreen()) {
                showNormal();
            } else {
                showFullScreen();
            }
        }
    }
    return true;
}

bool ProjectionWidget::handle_control_key(QKeyEvent* event) {
    if (control_ == nullptr) {
        return false;
    }
    if (event->key() == Qt::Key_F5 && event->type() == QEvent::KeyPress) {
        control_->on_start_projection();
        return true;
    }
    if (event->key() == Qt::Key_F6 && event->type() == QEvent::KeyPress) {
        control_->on_stop_projection();
        return true;
    }
    return false;
}

void ProjectionWidget::enable_test_ui_config(std::function<bool(ipc::TestVideoUiCommand)> send) {
    send_test_ui_config_ = std::move(send);
}

void ProjectionWidget::set_day_night_shortcuts(std::function<bool(bool)> send) {
    send_day_night_ = std::move(send);
}

std::optional<bool> ProjectionWidget::request_day_night(bool night) {
    if (!send_day_night_) return std::nullopt;
    const bool sent = send_day_night_(night);
    set_error(sent ? "" : "Could not change day/night");
    return sent;
}

void ProjectionWidget::set_margin_shortcuts(std::function<MarginReply(config::ContentMargins::Geometry)> send) {
    send_content_margins_ = std::move(send);
}

std::optional<ProjectionWidget::MarginReply> ProjectionWidget::request_content_margins(config::ScreenInsets margins) {
    if (!send_content_margins_) return std::nullopt;
    if (state_ != DisplayState::projecting || width_ == 0 || height_ == 0) {
        set_error("Start projection before changing margins");
        return std::nullopt;
    }
    cancel_touch();
    return send_content_margins_({{width_, height_}, margins});
}

bool ProjectionWidget::handle_margin_shortcut(QKeyEvent* event) {
    const int key = event->key();
    // Alt+D / Alt+N are always the display's own shortcuts, never phone keys.
    const bool day_night_key = key == Qt::Key_D || key == Qt::Key_N;
    if (!day_night_key && !send_test_ui_config_ && !send_content_margins_ && held_margin_keys_.isEmpty()) {
        return false;
    }
    if (event->isAutoRepeat()) { return held_margin_keys_.contains(key); }
    if (event->type() == QEvent::KeyRelease) { return held_margin_keys_.remove(key); }

    // A fresh press supersedes any release lost while the widget lacked focus.
    held_margin_keys_.remove(key);
    if (event->modifiers() != Qt::AltModifier) { return false; }

    // Day/night goes through SetDayNight, never the retired ui_theme (#343).
    if (day_night_key) {
        if (!send_day_night_) {
            set_error("Day/night needs a receiver with display.day_night");
        } else {
            static_cast<void>(request_day_night(key == Qt::Key_N));
        }
        held_margin_keys_.insert(key);
        return true;
    }

    if (send_content_margins_) {
        if (key < Qt::Key_1 || key > Qt::Key_3) return false;
        held_margin_keys_.insert(key);
        const int divisor = key - Qt::Key_1 + 1;
        static_cast<void>(request_content_margins({0, 0, static_cast<std::uint32_t>(width_ - width_ / divisor), 0}));
        return true;
    }
    if (!send_test_ui_config_) return false;
    using Command = ipc::TestVideoUiCommand;
    std::optional<Command> command;
    int divisor = 0;
    switch (key) {
    case Qt::Key_0: divisor = 1; break;
    case Qt::Key_1: command = Command::full; divisor = 1; break;
    case Qt::Key_2: command = Command::half; divisor = 2; break;
    case Qt::Key_3: command = Command::third; divisor = 3; break;
    default: return false;
    }
    // Match the release by key even if Alt has already been released.
    held_margin_keys_.insert(key);
    if (!command) {
        set_test_pane_divisor(divisor);
    } else if (!test_pane_ready()) {
        set_error("Live UI config requires a projecting 1280x720 stream");
    } else if (!send_test_ui_config_(*command)) {
        set_error("Could not send live UI config command");
    } else {
        if (divisor != 0) { set_test_pane_divisor(divisor); }
        set_error({});
    }
    return true;
}

void ProjectionWidget::keyPressEvent(QKeyEvent* event) {
    if (handle_control_key(event) || handle_view_key(event) || handle_margin_shortcut(event)) {
        event->accept();
        return;
    }
    deliver_key(event, true);
    event->accept();
}

void ProjectionWidget::keyReleaseEvent(QKeyEvent* event) {
    if (handle_control_key(event) || handle_view_key(event) || handle_margin_shortcut(event)) {
        event->accept();
        return;
    }
    deliver_key(event, false);
    event->accept();
}

void ProjectionWidget::mousePressEvent(QMouseEvent* event) {
    const auto pane = pane_rect();
    const auto point = event->position();
    if (event->button() == Qt::LeftButton && !pane.isEmpty() &&
        point.x() >= pane.x() && point.x() < pane.x() + pane.width() &&
        point.y() >= pane.y() && point.y() < pane.y() + pane.height()) {
        cancel_touch();
        touch_active_ = true;
        deliver_touch(event, TouchAction::down);
    }
    event->accept();
}

void ProjectionWidget::focusOutEvent(QFocusEvent* event) {
    cancel_touch();
    QWidget::focusOutEvent(event);
}

void ProjectionWidget::hideEvent(QHideEvent* event) {
    cancel_touch();
    QWidget::hideEvent(event);
}

void ProjectionWidget::cancel_touch() {
    if (!touch_active_) {
        return;
    }
    touch_active_ = false;
    input_.on_input(TouchEvent{touch_x_, touch_y_, TouchAction::up});
}

void ProjectionWidget::mouseMoveEvent(QMouseEvent* event) {
    if (touch_active_) {
        deliver_touch(event, TouchAction::move);
    }
    event->accept();
}

void ProjectionWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (touch_active_ && event->button() == Qt::LeftButton) {
        touch_active_ = false;
        deliver_touch(event, TouchAction::up);
    }
    event->accept();
}

void ProjectionWidget::deliver_key(QKeyEvent* event, bool pressed) {
    const std::int32_t keycode = android_keycode(event->key());
    if (keycode == 0) {
        return;
    }
    input_.on_input(KeyEvent{keycode, pressed});
}

void ProjectionWidget::deliver_touch(QMouseEvent* event, TouchAction action) {
    const QRect area = pane_rect();
    if (area.isEmpty() || input_width_ == 0 || input_height_ == 0) return;
    const QPointF local = event->position() - QPointF(area.topLeft());
    const auto source = video_source_rect();
    const auto map_axis = [](double position, int pane, int start, int drawable, int stream, int input) {
        if (stream == 0) {
            return static_cast<std::uint32_t>(std::clamp(static_cast<int>(position * input / pane), 0, input - 1));
        }
        // The phone reads touch relative to its content area, not the full
        // frame: live A26 run 2026-12-07 ignored margin-offset taps.
        static_cast<void>(start);
        const auto pixel = std::clamp(position * drawable / pane, 0.0, drawable - 1.0);
        return static_cast<std::uint32_t>(pixel * input / stream);
    };
    const auto x = map_axis(local.x(), area.width(), source.left(), source.width(), width_, input_width_);
    const auto y = map_axis(local.y(), area.height(), source.top(), source.height(), height_, input_height_);
    touch_x_ = x;
    touch_y_ = y;
    input_.on_input(TouchEvent{x, y, action});
}

std::unique_lock<std::mutex> ProjectionWidgetTestAccess::lock_upload_stats(ProjectionWidget& widget) {
    return std::unique_lock{widget.upload_stats_->mutex};
}

QQuickWindow* ProjectionWidgetTestAccess::upload_window(ProjectionWidget& widget) noexcept {
    return widget.upload_window_;
}

quick_video::UploadScene* ProjectionWidgetTestAccess::upload_scene(ProjectionWidget& widget) {
    return widget.upload_item_ ? &quick_video::UploadSceneTestAccess::scene(*widget.upload_item_) : nullptr;
}

} // namespace aa::display::qt_adapter
