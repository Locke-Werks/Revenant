#include "models/burst_timeline_model.h"

#include <algorithm>
#include <string>
#include <utility>

#include <QDateTime>
#include <QFile>
#include <QStringList>
#include <QVariantMap>

#include "models/capture_browser.h"
#include "models/engine_link.h"

namespace revenant::ui {

namespace {

constexpr std::int64_t kMsNs = 1'000'000;

[[nodiscard]] std::int64_t wall_now_ns()
{
    return QDateTime::currentMSecsSinceEpoch() * kMsNs;
}

[[nodiscard]] QString mhz_text(std::int64_t hz)
{
    return QString::number(static_cast<double>(hz) / 1e6, 'f', 4) + QStringLiteral(" MHz");
}

}  // namespace

BurstTimelineModel::BurstTimelineModel(QObject* parent) : QObject(parent)
{
    // Twice a second: often enough for the live edge to move smoothly at the
    // default zoom, and bursts close within one tick of their hang time.
    tick_.setInterval(500);
    connect(&tick_, &QTimer::timeout, this, &BurstTimelineModel::on_tick);
    tick_.start();
}

QObject* BurstTimelineModel::link() const
{
    return link_.data();
}

void BurstTimelineModel::setLink(QObject* link)
{
    auto* engine = qobject_cast<EngineLink*>(link);
    if (engine == link_.data()) {
        return;
    }
    if (link_ != nullptr) {
        disconnect(link_, nullptr, this, nullptr);
    }
    link_ = engine;
    feed_.forget_tracks();
    if (link_ != nullptr) {
        connect(link_, &EngineLink::detectionsChanged, this, &BurstTimelineModel::on_detections);
        connect(link_, &EngineLink::transcriptsArrived, this, &BurstTimelineModel::on_transcripts);
        connect(link_, &EngineLink::burstDecodedArrived, this, &BurstTimelineModel::on_decoded);
        connect(link_, &EngineLink::captureHitsChanged, this,
                &BurstTimelineModel::on_capture_hits);
        connect(link_, &EngineLink::connectionChanged, this, [this] { feed_.forget_tracks(); });
        // What arrived before the timeline was opened is skipped rather than
        // replayed: its detections are already gone, so it would attach to
        // nothing.
        if (!link_->captionFeed().empty()) {
            caption_serial_ = link_->captionFeed().back().serial;
        }
        if (!link_->burstDecodedFeed().empty()) {
            decoded_serial_ = link_->burstDecodedFeed().back().serial;
        }
    }
    emit linkChanged();
}

double BurstTimelineModel::nowMs() const
{
    return static_cast<double>(QDateTime::currentMSecsSinceEpoch());
}

QVariantList BurstTimelineModel::lanes() const
{
    QVariantList out;
    for (const std::int64_t hz : timeline().lanes()) {
        out.append(QVariantMap{{QStringLiteral("hz"), static_cast<double>(hz)},
                               {QStringLiteral("label"), mhz_text(hz)}});
    }
    return out;
}

double BurstTimelineModel::oldestMs() const
{
    if (timeline().bursts().empty()) {
        return nowMs();
    }
    return static_cast<double>(timeline().bursts().front().start_ns / kMsNs);
}

bool BurstTimelineModel::captureAvailable() const
{
    return link_ != nullptr && link_->connected() && !link_->captureText().isEmpty();
}

QVariantList BurstTimelineModel::bursts(double fromMs, double toMs) const
{
    QVariantList out;
    const auto from = static_cast<std::int64_t>(fromMs) * kMsNs;
    const auto to = static_cast<std::int64_t>(toMs) * kMsNs;
    for (const Burst* b : timeline().visible(from, to)) {
        QStringList ids;
        for (const std::string& id : b->ids()) {
            ids.append(QString::fromStdString(id));
        }
        out.append(QVariantMap{
            {QStringLiteral("id"), QVariant::fromValue<qulonglong>(b->id)},
            {QStringLiteral("laneHz"), static_cast<double>(b->lane_hz)},
            {QStringLiteral("hz"), static_cast<double>(b->center_hz)},
            {QStringLiteral("frequency"), mhz_text(b->center_hz)},
            {QStringLiteral("bandwidthHz"), static_cast<double>(b->bandwidth_hz)},
            {QStringLiteral("startMs"), static_cast<double>(b->start_ns / kMsNs)},
            {QStringLiteral("endMs"), static_cast<double>(b->end_ns / kMsNs)},
            {QStringLiteral("open"), b->open},
            {QStringLiteral("mode"), QString::fromStdString(b->mode)},
            {QStringLiteral("snr"), b->peak_snr_db},
            {QStringLiteral("ids"), ids.join(QStringLiteral("  "))},
            {QStringLiteral("decoded"), QString::fromStdString(b->decoded())},
            {QStringLiteral("transcript"), QString::fromStdString(b->transcript())},
        });
    }
    return out;
}

bool BurstTimelineModel::exportCsv(double fromMs, double toMs, const QUrl& file)
{
    const auto from = static_cast<std::int64_t>(fromMs) * kMsNs;
    const auto to = static_cast<std::int64_t>(toMs) * kMsNs;
    const std::vector<const Burst*> shown = timeline().visible(from, to);
    const QString path = file.isLocalFile() ? file.toLocalFile() : file.toString();
    QFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        set_note(QStringLiteral("could not write %1: %2").arg(path, out.errorString()));
        return false;
    }
    const std::string csv = burst_csv(shown);
    out.write(csv.data(), static_cast<qint64>(csv.size()));
    out.close();
    set_note(QStringLiteral("%1 bursts written to %2").arg(shown.size()).arg(path));
    return true;
}

void BurstTimelineModel::tune(qulonglong id)
{
    const Burst* b = timeline().find(id);
    if (b == nullptr || link_ == nullptr) {
        return;
    }
    // An empty mode lets the measurement choose, as a click on the span does;
    // a burst's mode is a label and not always a demodulator's name.
    link_->tuneReceiverToDetection(static_cast<double>(b->center_hz), QString(),
                                   static_cast<double>(b->bandwidth_hz));
    set_note(QStringLiteral("tuned to %1").arg(mhz_text(b->center_hz)));
}

void BurstTimelineModel::openCapture(qulonglong id)
{
    const Burst* b = timeline().find(id);
    if (b == nullptr || link_ == nullptr) {
        return;
    }
    if (!captureAvailable()) {
        set_note(QStringLiteral("the engine is not keeping a capture"));
        return;
    }
    // The shortest window of the capture panel's that reaches back to it.
    const std::int64_t age = wall_now_ns() - b->start_ns;
    QString window = QStringLiteral("24 h");
    for (const CaptureChoice& choice : kCaptureWindows) {
        if (choice.ns > age) {
            window = QString::fromUtf8(choice.label.data(), static_cast<qsizetype>(choice.label.size()));
            break;
        }
    }
    const std::int64_t half = std::max<std::int64_t>(b->bandwidth_hz / 2, 5'000);
    const QString band = QStringLiteral("%1:%2")
                             .arg(static_cast<double>(b->center_hz - half) / 1e6, 0, 'f', 6)
                             .arg(static_cast<double>(b->center_hz + half) / 1e6, 0, 'f', 6);
    capture_pending_ = id;
    capture_search_seen_busy_ = false;
    link_->searchCapture(window, band);
    set_note(QStringLiteral("looking for %1 in the capture").arg(mhz_text(b->center_hz)));
}

void BurstTimelineModel::clear()
{
    feed_.clear();
    emit changed();
}

void BurstTimelineModel::on_capture_hits()
{
    if (capture_pending_ == 0 || link_ == nullptr) {
        return;
    }
    if (link_->captureSearchBusy()) {
        capture_search_seen_busy_ = true;
        return;
    }
    if (!capture_search_seen_busy_) {
        return;
    }
    const std::uint64_t id = std::exchange(capture_pending_, 0);
    const Burst* b = timeline().find(id);
    if (b == nullptr) {
        return;
    }
    if (!link_->captureSearchFault().isEmpty()) {
        set_note(link_->captureSearchFault());
        return;
    }
    const QVariantList hits = link_->captureHits();
    if (hits.isEmpty()) {
        set_note(QStringLiteral("the capture holds nothing on %1 then").arg(mhz_text(b->center_hz)));
        return;
    }
    const std::string any = hits.front().toMap().value(QStringLiteral("uri")).toString().toStdString();
    const auto uri = burst_replay_uri(any, b->start_ns - kBurstSecondNs, b->end_ns + kBurstSecondNs);
    if (!uri) {
        set_note(QStringLiteral("the capture answered with no replay"));
        return;
    }
    link_->openSource(QString::fromStdString(*uri));
    set_note(QStringLiteral("replaying %1 from the capture").arg(mhz_text(b->center_hz)));
}

void BurstTimelineModel::on_detections()
{
    if (link_ == nullptr) {
        return;
    }
    feed_.anchor(static_cast<std::uint64_t>(link_->lastDecisionSample()),
                 static_cast<double>(link_->sourceRate()), wall_now_ns());
    feed_.detections(link_->detections());
}

void BurstTimelineModel::on_transcripts()
{
    if (link_ == nullptr) {
        return;
    }
    const std::int64_t now = wall_now_ns();
    for (const EngineLink::CaptionFeedEntry& entry : link_->captionFeed()) {
        if (entry.serial <= caption_serial_) {
            continue;
        }
        caption_serial_ = entry.serial;
        feed_.transcript(entry.transcript, now);
    }
    emit changed();
}

void BurstTimelineModel::on_decoded()
{
    if (link_ == nullptr) {
        return;
    }
    const std::int64_t now = wall_now_ns();
    for (const EngineLink::BurstDecodedEntry& entry : link_->burstDecodedFeed()) {
        if (entry.serial <= decoded_serial_) {
            continue;
        }
        decoded_serial_ = entry.serial;
        feed_.decoded(entry.message,
                      static_cast<std::int64_t>(link_->burstReceiverHz(entry.message.vrx)),
                      entry.arrived_ms * kMsNs, now);
    }
    emit changed();
}

void BurstTimelineModel::on_tick()
{
    const std::int64_t now = wall_now_ns();
    if (link_ != nullptr && link_->connected()) {
        // A plugin's receiver is a transmission for as long as it is open.
        for (const QVariant& v : link_->rackEntries()) {
            const QVariantMap e = v.toMap();
            if (!e.value(QStringLiteral("adopted")).toBool()) {
                continue;
            }
            const double hz = e.value(QStringLiteral("frequencyHz")).toDouble();
            if (hz <= 0.0) {
                continue;
            }
            BurstReceiver r;
            r.key = e.value(QStringLiteral("key")).toULongLong();
            r.hz = static_cast<std::int64_t>(hz);
            r.bandwidth_hz = static_cast<std::int64_t>(e.value(QStringLiteral("highHz")).toDouble() -
                                                       e.value(QStringLiteral("lowHz")).toDouble());
            r.mode = e.value(QStringLiteral("mode")).toString().toStdString();
            feed_.receiver(r, now - tick_.interval() * kMsNs, now);
        }
    }
    feed_.tick(now);
    emit changed();
}

void BurstTimelineModel::set_note(const QString& note)
{
    if (note == note_) {
        return;
    }
    note_ = note;
    emit noteChanged();
}

}  // namespace revenant::ui
