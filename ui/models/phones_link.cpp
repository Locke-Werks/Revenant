#include "models/phones_link.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <system_error>
#include <thread>
#include <utility>

#include <QByteArray>
#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QGuiApplication>
#include <QHash>
#include <QMimeData>
#include <QPointer>
#include <QVariant>

namespace revenant::ui {
namespace {

// The countdown's step, and how often the page looks for the things no event
// tells it of: the old gateway, the files beside this one, the sign-in entry.
constexpr std::chrono::milliseconds kTick{1000};

// How long a gateway started from here has to answer.
constexpr qint64 kStartMs = 15'000;

// The mutex revenant-webgate holds for the port it always serves;
// tools/webgate/host.cpp, instance_name.
constexpr wchar_t kOldGatewayMutex[] = L"Local\\Revenant-webgate-17700";

[[nodiscard]] QString text(const std::string& utf8) { return QString::fromStdString(utf8); }

[[nodiscard]] bool is_file(const std::filesystem::path& path)
{
    std::error_code ignored;
    return std::filesystem::is_regular_file(path, ignored);
}

}  // namespace

// ---------------------------------------------------------------------------
// The device rows
// ---------------------------------------------------------------------------

int PhonesModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : count(); }

QVariant PhonesModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= count()) {
        return {};
    }
    const Row& row = rows_[static_cast<std::size_t>(index.row())];
    switch (role) {
        case DeviceId: return text(row.device.id);
        case Name: return text(row.device.name);
        case Use: return row.use;
        case Address: return text(row.device.address);
        case Connected: return row.device.connected;
        case Controlling: return row.device.controlling;
        default: return {};
    }
}

QHash<int, QByteArray> PhonesModel::roleNames() const
{
    return {{DeviceId, "deviceId"}, {Name, "name"},           {Use, "use"},
            {Address, "address"},   {Connected, "connected"}, {Controlling, "controlling"}};
}

void PhonesModel::show(const std::vector<PhoneDevice>& devices, std::int64_t now_ms)
{
    const int before = count();
    for (int i = count() - 1; i >= 0; --i) {
        const std::string& id = rows_[static_cast<std::size_t>(i)].device.id;
        if (std::none_of(devices.begin(), devices.end(),
                         [&](const PhoneDevice& one) { return one.id == id; })) {
            beginRemoveRows({}, i, i);
            rows_.erase(rows_.begin() + i);
            endRemoveRows();
        }
    }
    for (std::size_t i = 0; i < devices.size(); ++i) {
        const PhoneDevice& device = devices[i];
        const int at = static_cast<int>(i);
        Row row{device, text(device_use_words(device, now_ms))};
        const auto from = rows_.begin() + at;
        const auto found = std::find_if(
            from, rows_.end(), [&](const Row& one) { return one.device.id == device.id; });
        if (found == rows_.end()) {
            beginInsertRows({}, at, at);
            rows_.insert(from, std::move(row));
            endInsertRows();
            continue;
        }
        if (found != from) {
            const int old = static_cast<int>(found - rows_.begin());
            beginMoveRows({}, old, old, {}, at);
            std::rotate(from, found, found + 1);
            endMoveRows();
        }
        if (Row& kept = rows_[i]; kept.device != row.device || kept.use != row.use) {
            kept = std::move(row);
            emit dataChanged(index(at), index(at));
        }
    }

    // The same id twice, which the gateway never sends, would leave a tail.
    if (rows_.size() > devices.size()) {
        beginRemoveRows({}, static_cast<int>(devices.size()), count() - 1);
        rows_.resize(devices.size());
        endRemoveRows();
    }
    if (count() != before) {
        emit countChanged();
    }
}

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

PhonesLink::PhonesLink(bool acting, QObject* parent)
    : QObject(parent), acting_(acting), pipe_name_(gateway_pipe_name()),
      old_mutex_(kOldGatewayMutex)
{
    if (const QString other = qEnvironmentVariable("REVENANT_GATEWAY_PIPE"); !other.isEmpty()) {
        stand_in_ = true;
        pipe_name_ = L"\\\\.\\pipe\\" + other.toStdWString();
        old_mutex_ = L"Local\\" + other.toStdWString() + L"-webgate";
    }
    const std::filesystem::path here(QCoreApplication::applicationDirPath().toStdWString());
    gateway_ = (here / L"revenant-gateway.exe").make_preferred();
    webgate_ = (here / L"revenant-webgate.exe").make_preferred();

    clock_.start();
    timer_.setInterval(kTick);
    connect(&timer_, &QTimer::timeout, this, &PhonesLink::tick);
}

PhonesLink::~PhonesLink() = default;

void PhonesLink::setWatching(bool on)
{
    if (on == watching()) {
        return;
    }
    ++generation_;
    if (!on) {
        timer_.stop();
        pipe_.reset();
        idle_watch_ = false;
        state_.disconnected();
        // A page that comes back starts clean, not with last time's result.
        static_cast<void>(state_.cancel_pairing());
        link_ = GatewayLink::Connecting;
        start_problem_.clear();
        firewall_problem_.clear();
        old_problem_.clear();
        sign_in_problem_.clear();
        show_devices();
        emit watchingChanged();
        emit changed();
        return;
    }

    look_around();
    if (acting_ || stand_in_) {
        link_ = GatewayLink::Connecting;
        const std::uint64_t mine = generation_;

        // Queued to this thread. The pipe is gone before this object is, so
        // the thread never posts to one that is not there.
        PhonesPipe::Events events;
        events.state = [this, mine](GatewayLink link) {
            QMetaObject::invokeMethod(
                this,
                [this, mine, link] {
                    if (mine == generation_) {
                        take_link(link);
                    }
                },
                Qt::QueuedConnection);
        };
        events.line = [this, mine](std::string line) {
            QMetaObject::invokeMethod(
                this,
                [this, mine, line = std::move(line)] {
                    if (mine == generation_) {
                        take_line(line);
                    }
                },
                Qt::QueuedConnection);
        };
        pipe_ = std::make_unique<PhonesPipe>(pipe_name_, std::move(events));
    } else {
        idle_watch_ = true;
        link_ = GatewayLink::Absent;
    }
    timer_.start();
    emit watchingChanged();
    emit changed();
}

void PhonesLink::take_link(GatewayLink link)
{
    if (link_ == GatewayLink::Connected && link != GatewayLink::Connected) {
        state_.disconnected();
        show_devices();
    }
    link_ = link;
    if (link == GatewayLink::Connected) {
        started_.forget();
        start_problem_.clear();
        pipe_->send(state_.ask_status());
    }
    emit changed();
}

void PhonesLink::take_line(const std::string& line)
{
    if (!state_.take(line, clock_.elapsed())) {
        return;
    }
    show_devices();
    if (pair_when_ready_ && canPair()) {
        pair_when_ready_ = false;
        pair();
    }
    emit changed();
}

void PhonesLink::show_devices()
{
    devices_.show(state_.devices(), QDateTime::currentMSecsSinceEpoch());
}

void PhonesLink::tick()
{
    state_.tick(clock_.elapsed());
    look_around();

    // The words for how long ago change with nothing having happened.
    show_devices();

    if (started_.started()) {
        if (const auto code = started_.exited(); code.has_value()) {
            started_.forget();
            start_problem_ = QStringLiteral("It started and stopped again, with code %1.").arg(*code);
        } else if (clock_.elapsed() - started_ms_ > kStartMs) {
            started_.forget();
            start_problem_ = QStringLiteral("It was started and has not answered.");
        }
    }
    if (const auto code = old_stop_.exited(); code.has_value()) {
        old_stop_.forget();
        if (*code != 0 && old_gateway_) {
            old_problem_ = QStringLiteral("It did not stop. End revenant-webgate.exe in Task "
                                          "Manager instead.");
        }
    }
    emit changed();
}

void PhonesLink::look_around()
{
    gateway_beside_ = is_file(gateway_);
    webgate_beside_ = is_file(webgate_);
    if (acting_ || stand_in_) {
        old_gateway_ = mutex_exists(old_mutex_);
        if (!old_gateway_) {
            old_problem_.clear();
        }
    }
    if (acting_) {
        const RunEntry entry = read_run_entry(kGatewayRunValue);
        sign_in_ = run_command_starts(entry.command, gateway_.wstring());
        sign_in_turned_off_ = sign_in_ && entry.turned_off;
    }
}

QString PhonesLink::notice() const
{
    PhonesFacts facts;
    facts.link = link_;
    facts.gateway_beside = gateway_beside_;
    facts.starting = started_.started();
    facts.status = state_.status().has_value() ? &*state_.status() : nullptr;
    switch (phones_notice(facts)) {
        case PhonesNotice::None: break;
        case PhonesNotice::Connecting: return QStringLiteral("connecting");
        case PhonesNotice::Missing: return QStringLiteral("missing");
        case PhonesNotice::NotRunning: return QStringLiteral("notRunning");
        case PhonesNotice::Starting: return QStringLiteral("starting");
        case PhonesNotice::Refused: return QStringLiteral("refused");
        case PhonesNotice::NoAddress: return QStringLiteral("noAddress");
        case PhonesNotice::FirewallUnread: return QStringLiteral("firewallUnread");
        case PhonesNotice::FirewallMissing: return QStringLiteral("firewallMissing");
    }
    return QStringLiteral("none");
}

QString PhonesLink::firewallText() const
{
    if (!state_.status().has_value()) {
        return {};
    }
    const GatewayStatus& status = *state_.status();
    return text(status.firewall_error.empty() ? firewall_words(status) : status.firewall_error);
}

QString PhonesLink::listeningText() const
{
    return state_.status().has_value() ? text(listening_words(*state_.status())) : QString();
}

QString PhonesLink::pairing() const
{
    switch (state_.pairing().view) {
        case PairingView::None: return QStringLiteral("none");
        case PairingView::Starting: return QStringLiteral("starting");
        case PairingView::Showing: return QStringLiteral("showing");
        default: return QStringLiteral("over");
    }
}

QString PhonesLink::pairingText() const { return text(pairing_words(state_.pairing())); }

QString PhonesLink::pairingUrl() const { return text(state_.pairing().url); }

QString PhonesLink::countdown() const
{
    return text(countdown_words(state_.pairing().deadline_ms - clock_.elapsed()));
}

bool PhonesLink::canPair() const
{
    return connected() && state_.status().has_value() && !state_.status()->listening.empty();
}

QString PhonesLink::deviceProblem() const { return text(state_.problem()); }

void PhonesLink::pair()
{
    if (!canPair()) {
        return;
    }
    pipe_->send(state_.start_pairing());
    emit changed();
}

void PhonesLink::endPairing()
{
    const std::string line = state_.cancel_pairing();
    if (!line.empty() && pipe_ != nullptr) {
        pipe_->send(line);
    }
    emit changed();
}

void PhonesLink::copyLink()
{
    if (state_.pairing().view != PairingView::Showing) {
        return;
    }
    auto* data = new QMimeData;
    data->setText(pairingUrl());

    // Kept out of the clipboard's history and off its other devices: the code
    // is good once and nothing should be holding it afterwards. Windows looks
    // at the first by its being there and at the other two for a zero DWORD.
    for (const char* format : {"ExcludeClipboardContentFromMonitorProcessing",
                               "CanIncludeInClipboardHistory", "CanUploadToCloudClipboard"}) {
        data->setData(QStringLiteral("application/x-qt-windows-mime;value=\"%1\"")
                          .arg(QLatin1StringView(format)),
                      QByteArray(4, '\0'));
    }
    QGuiApplication::clipboard()->setMimeData(data);
}

void PhonesLink::rename(const QString& device, const QString& name)
{
    const QString wanted = name.trimmed();
    if (pipe_ == nullptr || wanted.isEmpty()) {
        return;
    }
    pipe_->send(state_.rename(device.toStdString(), wanted.toStdString()));
    emit changed();
}

void PhonesLink::revoke(const QString& device)
{
    if (pipe_ == nullptr) {
        return;
    }
    pipe_->send(state_.revoke(device.toStdString()));
    emit changed();
}

void PhonesLink::startGateway()
{
    if (!acting_ || started_.started()) {
        return;
    }
    // A child of a raised window would be raised too, and this one serves the
    // network. Nor could this page talk to it from a window that is not.
    if (raised_by_uac()) {
        start_problem_ = QStringLiteral("This window runs as administrator, and the gateway must "
                                        "not. Open Revenant the ordinary way and start it there.");
        emit changed();
        return;
    }
    start_problem_ = text(started_.start(gateway_, {}));
    started_ms_ = clock_.elapsed();
    emit changed();
}

void PhonesLink::stopOldGateway()
{
    if (!acting_ || old_stop_.started()) {
        return;
    }
    old_problem_ = text(old_stop_.start(webgate_, L"--stop"));
    emit changed();
}

void PhonesLink::addFirewallRule()
{
    if (!acting_ || firewall_busy_) {
        return;
    }
    firewall_busy_ = true;
    firewall_problem_.clear();
    emit changed();

    // On a thread nothing waits for, since the prompt stays up for as long as
    // the operator leaves it. What it posts back goes to the application and
    // finds this object gone if the window closed meanwhile.
    std::thread([self = QPointer<PhonesLink>(this), program = gateway_, window = active_window()] {
        const std::string problem = run_elevated(program, L"firewall add", window);
        QCoreApplication* app = QCoreApplication::instance();
        if (app == nullptr) {
            return;
        }
        QMetaObject::invokeMethod(
            app,
            [self, problem] {
                if (self.isNull()) {
                    return;
                }
                self->firewall_busy_ = false;
                self->firewall_problem_ =
                    problem.empty() ? QString()
                                    : QStringLiteral("The rule was not added. %1.").arg(text(problem));
                if (self->connected()) {
                    self->pipe_->send(self->state_.ask_status());
                }
                emit self->changed();
            },
            Qt::QueuedConnection);
    }).detach();
}

void PhonesLink::setStartAtSignIn(bool on)
{
    if (!acting_) {
        return;
    }
    sign_in_problem_ =
        write_run_entry(kGatewayRunValue, on ? run_command(gateway_.wstring()) : std::wstring())
            ? QString()
            : QStringLiteral("Windows did not accept the change.");
    look_around();
    emit changed();
}

}  // namespace revenant::ui
