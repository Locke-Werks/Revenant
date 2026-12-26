// The Phones and tablets page's model: pairing a device with this computer's
// revenant-gateway, the devices already paired, and what stands in the way of
// either.
//
// What the page knows and says is models/phones_state.h and is tested there;
// the pipe and the processes are models/phones_windows.h. This is the part
// with signals and a clock in it.
//
// NOTHING HERE TOUCHES THE ENGINE. The gateway is a program of its own, so the
// page works with no engine, with one another client holds, and in the window
// `revenant-ui --pair` opens, which has no engine link at all.
//
// CONNECTED ONLY WHILE WATCHED. The page sets watching while it is on screen.
// The pipe is opened then and closed after, which is also what cancels a code
// left showing, because the gateway ties a code to its connection.
//
// REVENANT_GATEWAY_PIPE names another pipe, for a stand-in gateway in a test
// or a photograph. The old gateway is then looked for under that pipe's name
// with "-webgate" after it, so a stand-in decides about that as well. The
// server still has to be this user's.
//
// GUI thread only.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>

#include "models/phones_state.h"
#include "models/phones_windows.h"

namespace revenant::ui {

// The paired devices as rows. Changed row by row, so a name half typed into
// one of them survives the list being sent again.
class PhonesModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Role { DeviceId = Qt::UserRole + 1, Name, Use, Address, Connected, Controlling };

    using QAbstractListModel::QAbstractListModel;

    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
    [[nodiscard]] QHash<int, QByteArray> roleNames() const override;
    [[nodiscard]] int count() const { return static_cast<int>(rows_.size()); }

    void show(const std::vector<PhoneDevice>& devices, std::int64_t now_ms);

signals:
    void countChanged();

private:
    struct Row {
        PhoneDevice device;
        QString use;
    };
    std::vector<Row> rows_;
};

class PhonesLink : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool watching READ watching WRITE setWatching NOTIFY watchingChanged)

    // "none", "connecting", "missing", "notRunning", "starting", "refused",
    // "noAddress", "firewallUnread" or "firewallMissing".
    Q_PROPERTY(QString notice READ notice NOTIFY changed)
    Q_PROPERTY(QString firewallText READ firewallText NOTIFY changed)
    Q_PROPERTY(bool connected READ connected NOTIFY changed)
    Q_PROPERTY(QString listeningText READ listeningText NOTIFY changed)

    // Why the last thing asked of the gateway's program did not work.
    Q_PROPERTY(QString startProblem READ startProblem NOTIFY changed)
    Q_PROPERTY(QString firewallProblem READ firewallProblem NOTIFY changed)
    Q_PROPERTY(bool firewallBusy READ firewallBusy NOTIFY changed)

    // The gateway without pairing, revenant-webgate.exe.
    Q_PROPERTY(bool oldGateway READ oldGateway NOTIFY changed)
    Q_PROPERTY(bool oldGatewayStoppable READ oldGatewayStoppable NOTIFY changed)
    Q_PROPERTY(bool oldGatewayStopping READ oldGatewayStopping NOTIFY changed)
    Q_PROPERTY(QString oldGatewayProblem READ oldGatewayProblem NOTIFY changed)

    // "none", "starting", "showing" or "over".
    Q_PROPERTY(QString pairing READ pairing NOTIFY changed)
    Q_PROPERTY(bool paired READ paired NOTIFY changed)
    Q_PROPERTY(QString pairingText READ pairingText NOTIFY changed)
    Q_PROPERTY(QString pairingUrl READ pairingUrl NOTIFY changed)
    Q_PROPERTY(QString countdown READ countdown NOTIFY changed)
    Q_PROPERTY(bool canPair READ canPair NOTIFY changed)

    Q_PROPERTY(revenant::ui::PhonesModel* devices READ devices CONSTANT)
    Q_PROPERTY(QString deviceProblem READ deviceProblem NOTIFY changed)

    Q_PROPERTY(bool startAtSignIn READ startAtSignIn NOTIFY changed)
    Q_PROPERTY(bool signInTurnedOff READ signInTurnedOff NOTIFY changed)
    Q_PROPERTY(bool canStartAtSignIn READ canStartAtSignIn NOTIFY changed)
    Q_PROPERTY(QString signInProblem READ signInProblem NOTIFY changed)

public:
    // With acting false, which is a smoke run, it starts and stops nothing,
    // writes nothing, reads no sign-in entry and connects to no gateway but a
    // stand-in's.
    explicit PhonesLink(bool acting, QObject* parent = nullptr);
    ~PhonesLink() override;

    [[nodiscard]] bool watching() const { return pipe_ != nullptr || idle_watch_; }
    void setWatching(bool on);

    [[nodiscard]] QString notice() const;
    [[nodiscard]] QString firewallText() const;
    [[nodiscard]] bool connected() const { return link_ == GatewayLink::Connected; }
    [[nodiscard]] QString listeningText() const;
    [[nodiscard]] QString startProblem() const { return start_problem_; }
    [[nodiscard]] QString firewallProblem() const { return firewall_problem_; }
    [[nodiscard]] bool firewallBusy() const { return firewall_busy_; }
    [[nodiscard]] bool oldGateway() const { return old_gateway_; }
    [[nodiscard]] bool oldGatewayStoppable() const { return webgate_beside_; }
    [[nodiscard]] bool oldGatewayStopping() const { return old_stop_.started(); }
    [[nodiscard]] QString oldGatewayProblem() const { return old_problem_; }
    [[nodiscard]] QString pairing() const;
    [[nodiscard]] bool paired() const { return state_.pairing().view == PairingView::Paired; }
    [[nodiscard]] QString pairingText() const;
    [[nodiscard]] QString pairingUrl() const;
    [[nodiscard]] QString countdown() const;
    [[nodiscard]] bool canPair() const;
    [[nodiscard]] PhonesModel* devices() { return &devices_; }
    [[nodiscard]] QString deviceProblem() const;
    [[nodiscard]] bool startAtSignIn() const { return sign_in_; }
    [[nodiscard]] bool signInTurnedOff() const { return sign_in_turned_off_; }
    [[nodiscard]] bool canStartAtSignIn() const { return gateway_beside_; }
    [[nodiscard]] QString signInProblem() const { return sign_in_problem_; }

    Q_INVOKABLE void pair();

    // Cancels a code that is out, or puts away the result of one that is over.
    Q_INVOKABLE void endPairing();
    Q_INVOKABLE void copyLink();
    Q_INVOKABLE void rename(const QString& device, const QString& name);
    Q_INVOKABLE void revoke(const QString& device);
    Q_INVOKABLE void startGateway();
    Q_INVOKABLE void stopOldGateway();
    Q_INVOKABLE void addFirewallRule();
    Q_INVOKABLE void setStartAtSignIn(bool on);

    // Asks for a code as soon as the gateway answers, for --show-code.
    void pairWhenReady() { pair_when_ready_ = true; }

signals:
    void changed();
    void watchingChanged();

private:
    void take_link(GatewayLink link);
    void take_line(const std::string& line);
    void tick();
    void look_around();
    void show_devices();

    bool acting_;
    std::wstring pipe_name_;
    bool stand_in_ = false;
    std::wstring old_mutex_;
    std::filesystem::path gateway_;
    std::filesystem::path webgate_;

    std::unique_ptr<PhonesPipe> pipe_;

    // Watched with no pipe to open: a smoke run with no stand-in.
    bool idle_watch_ = false;

    // Counts connections of this object, so an event still queued from a pipe
    // that has been closed is not taken for one of the next.
    std::uint64_t generation_ = 0;

    GatewayLink link_ = GatewayLink::Connecting;
    PhonesState state_;
    PhonesModel devices_;
    QTimer timer_;
    QElapsedTimer clock_;

    bool gateway_beside_ = false;
    bool webgate_beside_ = false;
    bool old_gateway_ = false;
    bool sign_in_ = false;
    bool sign_in_turned_off_ = false;
    bool pair_when_ready_ = false;

    StartedProcess started_;
    qint64 started_ms_ = 0;
    StartedProcess old_stop_;
    bool firewall_busy_ = false;

    QString start_problem_;
    QString firewall_problem_;
    QString old_problem_;
    QString sign_in_problem_;
};

}  // namespace revenant::ui
