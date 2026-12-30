// revenant-ui: the window that draws what the engine is hearing.
//
// It is a client and nothing else. It opens no radio and never sees an
// I/Q sample: everything on screen arrives through core/rpc/client.h over
// a socket, which is the split core/rpc/types.h explains and the reason
// this is a second process rather than a second window in revenant-cli.
// The one signal processing it does is on the audio it plays: the rack's
// mix in audio/audio_mix.h resamples, levels and limits what the engine
// sends. WHAT THIS PARAGRAPH USED TO SAY: "It holds no DSP, opens no
// device and never sees a sample", which the mix made false on 2026-09-23.
//
// USAGE
//
//   revenant-ui [address] [port] [--every-nth N] [--smoke-seconds N]
//               [--receiver FREQ:MODE ...] [--decode NAME] [--rds]
//               [--signal-decoder] [--auto-dv]
//               [--auto-voice]
//               [--grab-receivers FILE] [--palette QUERY] [--keymap]
//               [--grab-main FILE] [--frame-stats FILE] [--maximise]
//               [--on-top] [--memories FILE] [--panel NAME]
//               [--preview-import FILE] [--open-recording PATH[:CENTER] ...]
//               [--fake-transcripts]
//   revenant-ui --pair
//
// --pair opens one small window with the settings' Phones and tablets page in
// it and nothing else: qml/PairWindow.qml. It connects to no engine, starts
// none, opens no radio and writes no settings, so it runs beside an ordinary
// window or without one. With --smoke-seconds and --grab-main it is
// photographed as the main window is, and --show-code, which needs
// --smoke-seconds, asks for a pairing code as soon as the gateway answers.
// REVENANT_GATEWAY_PIPE names a stand-in gateway's pipe for that; a smoke run
// without it talks to no gateway. models/phones_link.h has both rules.
//
// --fake-transcripts IS FOR TESTING AND NOTHING ELSE. It feeds a made-up
// transcript every few seconds through the path a real one takes, onto the
// rows the span waterfall has just drawn and beside a receiver in the rack,
// so the captions, the hover card and the decode log's speech lines can be
// looked at and timed against an engine that does not transcribe, which on
// 2026-10-03 was every engine. Every fake says it is a test caption. The
// environment variable REVENANT_UI_FAKE_TRANSCRIPTS=1 does the same, so a run
// started by scripts/frame-budget.ps1, which passes its own arguments, can
// carry captions. EngineLink::startFakeTranscripts has the rest.
//
// --smoke-seconds is for CI, which has no screen and no one to close the
// window: it runs on the offscreen platform unless QT_QPA_PLATFORM names
// another, loads the QML, runs for N seconds and exits, 0 if the QML loaded
// and logged no warning and 1 otherwise. It writes no settings, so a run on a
// developer's machine leaves their remembered engine and windows alone, and
// it opens no sound card, so it makes no noise on one either. The
// engine need not be running: a window waiting for one is a state the QML
// has to draw too.
//
// --receiver opens a receiver at FREQ in MODE once a source is open that
// reaches it, FREQ in the frequency box's grammar with bare numbers in hertz,
// "14005000:usb" or "145.005M:nfm". It may be given up to eight times: the first
// is the focused receiver and the rest are held in the rack, which is how the
// rack is photographed. --decode names a decoder to attach to the first,
// or auto, and switches decoding on. --rds switches the RDS section on for
// the first, which on a wfm one raises it to the composite rate as the switch
// in the window does. --signal-decoder turns the first one's signal decoder
// plugin on, once the engine says one reads its mode. --auto-dv turns the rack's auto DV switch on, so a
// measured run carries the receivers it opens, and --auto-voice does the same
// for auto voice. --grab-receivers pops the
// receivers out of the main window, where a smoke run otherwise leaves them docked, and writes the
// receiver window to FILE as a PNG when the run ends; --grab-main with them
// docked photographs them in the main window. Together they drive and photograph the rack and
// the decode and RDS sections with nobody at the mouse, which is what they are
// for: a window on the offscreen platform takes no input from, and puts
// nothing on, the desktop it runs beside.
//
// --palette opens the main window's command palette with QUERY typed into it,
// and --keymap opens its key map; --grab-main writes the main window to FILE
// as a PNG when a smoke run ends. They photograph the keyboard's two overlays
// the same way, without a key being pressed on anybody's desktop. A smoke run
// also fails when ui/qml/Commands.qml lacks a handler the key table names,
// which is the one check on that table that has to run the QML to be made.
//
// --frame-stats times every frame each window draws and what the display
// items spend on it, and on the way out writes the figures to FILE as JSON
// and one line to stderr; render/frame_probe.h and models/frame_stats.h are
// the instrument and docs/ui-spectrum.md, "Frame budget", says what it is
// for. It works with or without --smoke-seconds, and a smoke run with
// QT_QPA_PLATFORM=windows is a timed run in a real window that still opens
// no sound card. --maximise opens the main window maximised, because a smoke
// run restores no geometry and the frame budget is about the size the span is
// actually used at, not the QML's default.
// --memories reads the frequency manager's list from FILE instead of the
// user's own, and never writes it; a smoke run without it starts with an empty
// list and no file at all. --panel opens one of the top bar's panels by the
// name the key table uses, "memories" or "radio" ("detections" went with its
// panel on 2026-09-23; the detector is the control row now), and
// --preview-import reads FILE into the frequency manager's import preview.
// With --grab-main they photograph the frequency manager on sample memories.
// --open-recording PATH[:CENTER] opens a recording at startup through the
// picker's own path: the header is read, the centre goes in its box, and the
// open is sent if nothing is missing, otherwise the section shows what is and
// the reason goes to stderr. CENTER takes the frequency box's grammar, and is
// needed for a file that records none, which is every KF4FIC WAV. Given more
// than once, each earlier one goes on the recent list as though it had been
// opened and the last is the one opened. --open-panel NAME is the same flag as
// --panel, kept because the recording lane's scripts name it, so a smoke run
// can photograph the picker with --panel radio; a native file dialog cannot be
// driven offscreen, and these are how the recording path is exercised without
// one.
//
// --on-top keeps both windows above every other window, for a measurement.
// A window started from a background process opens behind whatever is in
// front, and a window covered by others is timed as something else: DWM does
// not compose it, so its swap chain never waits for the display, and Windows
// 11 serves an occluded process's timers at the 15.6 ms tick. Measured on
// 2026-09-23 with a one-rectangle Qt Quick window at 120 Hz: 64.0 frames a
// second behind two maximised windows, 119.3 kept on top. It takes the screen
// from whoever is at it, so scripts/frame-budget.ps1 passes it only when
// asked to with -OnTop.
//
// Loopback and a default port when nothing is given, because the ordinary
// case is an engine on the same machine and a remote engine is a decision
// somebody makes on purpose. core/rpc/server.h binds 127.0.0.1 by default,
// for a reason that is close to this one and not the same.
//
// WHAT THIS PARAGRAPH USED TO SAY
//
// It ended "for the same reason: there is no authentication on this
// interface yet". There is. Authenticator.login takes a pre-shared token
// before a caller holds a Session at all, this process reads that token in
// resolve_token below, and ServerOptions::token is a create() failure when
// empty rather than an off switch. The sentence stopped being true on
// 2026-09-20 and is recorded rather than swapped, because a reader deciding
// whether to expose the port was being told the control was absence.
//
// What the loopback default is for NOW is narrower and still load-bearing:
// the wire is plaintext, so a token crossing a routable interface is
// readable and replayable by anything on the path. Off loopback still means
// a tunnel. core/rpc/server.h carries the full record.
//
// STARTING THE ENGINE
//
// When the address is 127.0.0.1 or localhost, revenant-engine.exe is beside
// this executable, and nothing answers on the port, the window starts
// `revenant-engine --no-source --port <port>` itself, with no console, inside
// a Job object that ends it when the window ends, crash included. An engine
// that is already answering is used and never touched. That is the installed
// layout, where the Start Menu opens this window and nothing else would start
// an engine; a development build of ui/ has no engine beside it and behaves
// as it did before. models/engine_start.h has the rules and their reasons and
// models/engine_launcher.h the Job object. On its first connection to an
// engine it started, the window reopens the radio used last, or opens the
// radio panel when there is none; see EngineLink::consider_last_source.
//
// A smoke run starts one on the same terms. CI's smoke run and
// scripts/frame-budget.ps1 are unaffected: CI runs the client out of ui/'s
// own build tree with no engine beside it, and the frame budget starts its
// engine first and passes its port, which then answers.

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <QAccessible>
#include <QFont>
#include <QGuiApplication>
#include <QIcon>
#include <private/qguiapplication_p.h>
#include <qpa/qplatformaccessibility.h>
#include <qpa/qplatformintegration.h>
#include <QImage>
#include <QQuickWindow>
#include <QObject>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickStyle>
#include <QRect>
#include <QScreen>
#include <QSettings>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QWindow>

#include "audio/audio_player.h"
#include "models/capture_settings.h"
#include "models/engine_launcher.h"
#include "models/engine_link.h"
#include "models/engine_start.h"
#include "models/frequency_entry.h"
#include "models/frequency_manager.h"
#include "models/pane_layout_store.h"
#include "models/phones_link.h"
#include "models/ui_scale_settings.h"
#include "models/receiver_placement_store.h"
#include "models/recording_link.h"
#include "models/settings.h"
#include "render/frame_probe.h"
#include "render/hdr_output.h"
#include "render/window_pacer.h"

// main() is at global scope, unlike everything it constructs. An alias
// rather than a using-directive, so the keys still read as settings::
// here exactly as they do inside the client.
namespace settings = revenant::ui::settings;

namespace {

// THE ACCESSIBILITY STORM. Once any program on the machine listens to UI
// Automation, Qt raises an event for every change of a label's text or a
// control's value, and to raise it Windows asks Qt for the item's runtime id,
// which Qt answers by walking the item tree down from the window. With a rack
// of fifty receivers each moving a meter, the calls list and the captions
// changing, that walk ran thousands of times a second on the GUI thread and
// took the waterfall from 48 rows a second to 12 (sampled with cdb on
// 2026-11-09: QAccessible::updateAccessibility, then
// UiaRaiseAutomationPropertyChangedEvent, then QAccessibleQuickWindow::child
// recursing). So those per-value events are not raised. Focus, structure,
// selection and the rest still are, so a screen reader can still move
// through the window; it is not told every time a meter moves.
void filter_accessibility_update(QAccessibleEvent* event)
{
    switch (event->type()) {
    case QAccessible::NameChanged:
    case QAccessible::DescriptionChanged:
    case QAccessible::ValueChanged:
    case QAccessible::TextUpdated:
    case QAccessible::TextInserted:
    case QAccessible::TextRemoved:
    case QAccessible::TextCaretMoved:
    case QAccessible::TextAttributeChanged:
    case QAccessible::TextColumnChanged:
    case QAccessible::LocationChanged:
        return;
    default:
        break;
    }
    if (QPlatformAccessibility* platform =
            QGuiApplicationPrivate::platformIntegration()->accessibility()) {
        platform->notifyAccessibilityUpdate(event);
    }
}

// USAGE at the top of this file, for --help and an unknown option.
constexpr const char* kUsage =
    "usage: revenant-ui [address] [port] [--every-nth N] [--smoke-seconds N]\n"
    "                   [--receiver FREQ:MODE ...] [--decode NAME] [--rds]\n"
    "                   [--signal-decoder] [--auto-dv]\n"
    "                   [--auto-voice]\n"
    "                   [--grab-receivers FILE] [--grab-main FILE] [--grab-size WxH]\n"
    "                   [--palette QUERY] [--keymap] [--frame-stats FILE] [--maximise]\n"
    "                   [--on-top] [--memories FILE] [--panel NAME]\n"
    "                   [--preview-import FILE] [--open-recording PATH[:CENTER] ...]\n"
    "                   [--fake-transcripts]\n"
    "       revenant-ui --pair\n";

// The port the engine and this window agree on without either naming one.
// revenant-engine binds 17690 by default and says why in tools/engined/main.cpp,
// which cites this constant; --port 0 there still binds whatever is free, for
// a supervisor running two engines on one machine.
//
// WHAT THIS PARAGRAPH USED TO SAY. It began "The engine publishes no default
// port", and said the number was this client's own choice, to be replaced
// "when a daemon names one". The engine named this one on 2026-09-22, so the
// two now have to change together.
constexpr std::uint16_t kDefaultPort = 17690;

// Every frame.
//
// This was ten, on the belief that the engine makes three hundred frames a
// second and a waterfall wants about thirty. It does not. A frame covers one
// uploaded block, and at the defaults revenant-engine runs, 2.4 MS/s in
// 65536-sample blocks, that is 36.6 a second: measured on an RTL-SDR v3 at
// 98.1 MHz as 633 frames sent over 172 s with this client asking for one in
// ten, which is 3.7 a second reaching the display. A waterfall at 3.7 rows a
// second takes over two minutes to fill a 600-row item and does not read as
// a live radio while it does.
//
// So one, and the engine sets the rate: a source at 1.97 MS/s or more keeps
// its block, and a slower one, a recording most often, gets smaller blocks so
// rows still arrive at revenant-engine's --rows, 30 a second by default
// (EngineConfig::spectrum_rows_per_second). A client on
// a slower machine, or one watching a much faster source, turns it down with
// --every-nth; the engine drops what is not asked for before copying it, so
// that costs the engine less rather than more.
constexpr std::uint32_t kDefaultEveryNth = 1;

[[nodiscard]] bool parse_u32(std::string_view text, std::uint32_t& out)
{
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

// Where a window was, and for a window that can be closed without quitting,
// whether it was open. One of these per top-level window, living in main's
// frame, which outlives exec() and therefore every lambda that writes it.
struct RememberedWindow {
    QRect windowed;
    QWindow::Visibility visibility = QWindow::Windowed;
    bool open = true;
};

struct WindowKeys {
    QLatin1StringView geometry;
    QLatin1StringView visibility;

    // Empty for the main window, which is never closed without quitting.
    QLatin1StringView open;
};

// WHERE A WINDOW WAS, RESTORED HERE AND NOT IN THE QML.
//
// QtCore's QML Settings type would do this in four lines, and it
// would add a QML module to what windeployqt has to find and to what
// the Forge installer has to carry. This is the same four lines in
// C++ against the QSettings the rest of the client already uses, and
// it keeps every key in ui/models/settings.h where a typo is a
// compile error.
//
// It was written inline for the one window there was, and became a function
// when the receivers moved into a window of their own on 2026-09-22.
//
// THE GEOMETRY IS CHECKED AGAINST A SCREEN BEFORE IT IS APPLIED. A
// window restored onto a monitor that has since been unplugged comes
// up off-screen, with no title bar to drag it back by, and the only
// repair is editing the registry. So a remembered rectangle that
// intersects no available screen is discarded and the window opens
// where QML put it.
void remember_window(QGuiApplication& app, QWindow* window, const QSettings& store,
                     const WindowKeys& keys, RememberedWindow& remembered)
{
    const QRect saved = store.value(keys.geometry).toRect();
    if (saved.isValid()) {
        bool on_a_screen = false;
        for (const QScreen* screen : QGuiApplication::screens()) {
            if (screen->availableGeometry().intersects(saved)) {
                on_a_screen = true;
                break;
            }
        }
        if (on_a_screen) {
            window->setGeometry(saved);
        }
    }

    // Open or closed, for a window that can be one without the other. Open is
    // the default, so the first launch shows every window there is.
    if (!keys.open.isEmpty()) {
        remembered.open = store.value(keys.open, true).toBool();
        window->setVisible(remembered.open);
    }

    // Maximised comes back maximised. Without this a window that was
    // maximised is restored to whatever size it had before it was,
    // which is not where the operator left it.
    //
    // Only these two are honoured. Minimised, hidden and full screen
    // are all states a window can be left in by something other than
    // a preference, and coming up in any of them looks like the
    // client failed to start.
    const auto visibility = static_cast<QWindow::Visibility>(
        store.value(keys.visibility, static_cast<int>(QWindow::Windowed)).toInt());
    if (visibility == QWindow::Maximized && remembered.open) {
        window->setVisibility(QWindow::Maximized);
    }

    // CACHED WHILE THE WINDOW IS ALIVE AND WRITTEN ONCE ON THE WAY
    // OUT, WHICH IS NOT WHERE THIS STARTED.
    //
    // The obvious arrangement is to read window->geometry() from
    // aboutToQuit. Measured on this Qt: it does not work, and it
    // fails silently. By the time aboutToQuit runs the window has
    // already been closed, so visibility() is Hidden and geometry()
    // is not the rectangle anybody left it at. The first version of
    // this wrote "visibility 0" and no geometry at all, on a window
    // that had been moved to a new position seconds earlier, and
    // nothing about that looks wrong until the next launch comes up
    // in the old place.
    //
    // So the last WINDOWED rectangle and the last real visibility are
    // cached as they change, and the quit handler only writes what
    // was cached.
    //
    // Caching and not writing, because the two settings have opposite
    // costs. A volume change is one event an operator made and is
    // written as it happens. A geometry change is a continuous stream
    // of them during a drag, and writing each would be a registry
    // write per frame of the resize.
    //
    // geometry() and setGeometry() are the pair, deliberately: both
    // are the CLIENT area. Mixing them with frameGeometry walks the
    // window down and right by the title bar height on every launch,
    // because what was saved includes the frame and what is restored
    // does not.
    //
    // Seeded from what was just restored, so a session in which the
    // operator moves nothing writes back what they left rather than
    // a default. The visibility in particular has to be seeded here:
    // setVisibility above already fired visibilityChanged, before
    // the handler below existed to hear it.
    remembered.windowed = window->geometry();
    remembered.visibility =
        visibility == QWindow::Maximized ? QWindow::Maximized : QWindow::Windowed;

    const auto note_geometry = [window, &remembered] {
        // A maximised window's geometry is the screen, which is not
        // where it would go if it were unmaximised, and Qt does not
        // publish the restore rectangle. So only the windowed
        // rectangle is ever recorded and the last one survives being
        // maximised.
        if (window->visibility() == QWindow::Windowed) {
            remembered.windowed = window->geometry();
        }
    };
    QObject::connect(window, &QWindow::xChanged, window, note_geometry);
    QObject::connect(window, &QWindow::yChanged, window, note_geometry);
    QObject::connect(window, &QWindow::widthChanged, window, note_geometry);
    QObject::connect(window, &QWindow::heightChanged, window, note_geometry);

    QObject::connect(window, &QWindow::visibilityChanged, window,
                     [&remembered](QWindow::Visibility now) {
                         // Only the two states that are a preference.
                         // Hidden is what a close looks like, and
                         // minimised and full screen are things that
                         // happen to a window rather than choices
                         // about where it lives.
                         if (now == QWindow::Windowed || now == QWindow::Maximized) {
                             remembered.visibility = now;
                         }
                     });

    // Whether a closable window is open is the one thing a close IS a
    // preference about, so here Hidden counts.
    if (!keys.open.isEmpty()) {
        QObject::connect(window, &QWindow::visibleChanged, window,
                         [&remembered](bool visible) { remembered.open = visible; });
    }

    QObject::connect(&app, &QGuiApplication::aboutToQuit, window, [keys, &remembered] {
        QSettings out;
        out.setValue(keys.visibility, static_cast<int>(remembered.visibility));
        out.setValue(keys.geometry, remembered.windowed);
        if (!keys.open.isEmpty()) {
            out.setValue(keys.open, remembered.open);
        }
    });
}

// --pair: the Phones and tablets page in a window of its own. Returns the exit
// code. smoke_seconds is 0 for an ordinary run.
int run_pair_window(QGuiApplication& app, std::uint32_t smoke_seconds, bool show_code,
                    const QString& grab, const QSize& grab_size, bool icon_loaded)
{
    revenant::ui::PhonesLink phones(smoke_seconds == 0);
    if (show_code) {
        phones.pairWhenReady();
    }
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("phones"), &phones);
    int qml_warnings = 0;
    if (smoke_seconds != 0) {
        QObject::connect(&engine, &QQmlApplicationEngine::warnings, &app,
                         [&qml_warnings](const QList<QQmlError>& errors) {
                             qml_warnings += static_cast<int>(errors.size());
                             for (const QQmlError& error : errors) {
                                 std::fprintf(stderr, "smoke: %s\n",
                                              error.toString().toLocal8Bit().constData());
                             }
                         });
    }
    engine.loadFromModule("Revenant", "PairWindow");
    if (engine.rootObjects().isEmpty()) {
        return 1;
    }
    if (smoke_seconds == 0) {
        return QGuiApplication::exec();
    }

    auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst());
    if (window != nullptr && grab_size.isValid()) {
        window->resize(grab_size);
    }
    QTimer::singleShot(std::chrono::seconds(smoke_seconds), &app, [window, grab] {
        const QImage shot = window != nullptr && !grab.isEmpty() ? window->grabWindow() : QImage();
        if (!grab.isEmpty() && (shot.isNull() || !shot.save(grab))) {
            std::fprintf(stderr, "--grab-main: could not write %s\n", qPrintable(grab));
            QCoreApplication::exit(1);
            return;
        }
        QCoreApplication::exit(0);
    });
    if (const int code = QGuiApplication::exec(); code != 0) {
        return code;
    }
    if (qml_warnings > 0 || !icon_loaded) {
        std::fprintf(stderr, "smoke: %d QML warning(s)%s\n", qml_warnings,
                     icon_loaded ? "" : ", and the application icon did not load");
        return 1;
    }
    std::fputs("smoke: loaded and ran without a QML warning\n", stderr);
    return 0;
}

}  // namespace

int main(int argc, char* argv[])
{
    // Looked for before the application exists, because the platform is
    // chosen when it is constructed. The value is parsed properly below.
    bool smoke = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--smoke-seconds") {
            smoke = true;
        }
        if (std::string_view(argv[i]) == "--frame-stats") {
            revenant::ui::FrameProbe::prepare();
        }
    }
    if (smoke && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }

    // The interface scale, which Qt only reads as the application is made.
    // The names are spelled out because the application that sets them for
    // every later QSettings does not exist yet. See models/ui_scale_settings.h.
    if (!smoke && qEnvironmentVariableIsEmpty("QT_SCALE_FACTOR")) {
        const QSettings early(QStringLiteral("Locke Werks"), QStringLiteral("Revenant"));
        const int percent = revenant::ui::ui_scale_percent(
            early.value(revenant::ui::settings::kUiScale, 1.0).toDouble());
        if (percent != 100) {
            qputenv("QT_SCALE_FACTOR", QByteArray::number(percent / 100.0));
        }
    }

    QGuiApplication app(argc, argv);
    QAccessible::installUpdateHandler(filter_accessibility_update);
    QGuiApplication::setApplicationName(QStringLiteral("Revenant"));
    QGuiApplication::setOrganizationName(QStringLiteral("Locke Werks"));

    // Every window's title bar, taskbar button and Alt-Tab entry. The file is
    // assets/revenant.ico, the one the executable's own icon resource holds,
    // compiled into the Qt resources by ui/CMakeLists.txt. An icon with no
    // sizes means the qico plugin did not load. Said on stderr rather than
    // through qWarning, which a GUI-subsystem binary sends to the debugger,
    // and a smoke run fails on it, because a payload that dropped qico.dll
    // otherwise ships a generic icon without a word.
    bool icon_loaded = false;
    {
        const QIcon icon(QStringLiteral(":/revenant.ico"));
        icon_loaded = !icon.availableSizes().isEmpty();
        if (icon_loaded) {
            QGuiApplication::setWindowIcon(icon);
        } else {
            std::fputs("revenant-ui: the application icon did not load; "
                       "is imageformats/qico.dll beside the executable?\n",
                       stderr);
        }
    }

    // Basic rather than the platform style. The platform styles refuse to be
    // customised at all, and every colour here is tied to the colour map the
    // spectrum draws with.
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    // Segoe UI Variable, which ships with Windows 11 and is the one family
    // the interface is drawn in. Set on the application rather than per
    // control so a Text with no font of its own gets it too, and qml/Theme.qml
    // names the same family for the controls that set one.
    //
    // A LIST AND NOT ONE NAME. With the single name, the QML text resolved it
    // and the detection labels, which render/spectrum_item.cpp paints through
    // QPainter from this same application font, came out in a serif: the
    // painter's lookup did not find the variable font's instance name and
    // fell back to the GDI default rather than to anything sans. Plain Segoe
    // UI second means a lookup that misses the first lands on the older cut
    // of the same design.
    {
        QFont interface_font;
        interface_font.setFamilies(
            {QStringLiteral("Segoe UI Variable Text"), QStringLiteral("Segoe UI")});
        interface_font.setPixelSize(12);
        QGuiApplication::setFont(interface_font);
    }

    // WHERE THE ENGINE WAS LAST TIME, UNDER WHAT ARGV SAYS AND OVER THE
    // COMPILED DEFAULT.
    //
    // Three layers and the order is deliberate. A remembered value is a
    // convenience and a command line is an instruction: a shortcut or a
    // script that names an address is naming it for a reason, and a
    // remembered one that overrode it would be unexplainable from outside
    // the window. So argv wins, the remembered value fills in what argv
    // leaves out, and the loopback default is what a first run gets.
    //
    // Read before the parse and written after it, so a rejected port does
    // not get remembered.
    const QSettings store;
    QString address =
        store.value(settings::kEngineAddress, QStringLiteral("127.0.0.1")).toString();
    auto port = static_cast<std::uint16_t>(
        store.value(settings::kEnginePort, kDefaultPort).toUInt());
    if (port == 0) {
        // A stored zero is a settings file somebody edited. Zero binds an
        // ephemeral port on the server side and is not a thing to connect
        // to, so it falls back rather than being tried.
        port = kDefaultPort;
    }
    std::uint32_t every_nth = kDefaultEveryNth;
    std::uint32_t smoke_seconds = 0;
    QStringList startup_receivers;
    QString startup_decoder;
    bool startup_rds = false;
    bool startup_signal_decoder = false;
    bool startup_auto_dv = false;
    bool startup_auto_voice = false;
    QString grab_receivers;
    QString grab_main;
    QSize grab_size;
    QString palette_query;
    bool palette_wanted = false;
    bool keymap_wanted = false;
    QString frame_stats;
    bool maximise = false;
    bool on_top = false;
    bool pair_window = false;
    bool show_code = false;
    QString memories_file;
    QString open_panel;
    QString preview_import;
    QStringList startup_recordings;
    bool fake_transcripts = qEnvironmentVariableIntValue("REVENANT_UI_FAKE_TRANSCRIPTS") != 0;

    const QStringList args = QGuiApplication::arguments();
    QStringList positional;
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == QStringLiteral("--open-recording") && i + 1 < args.size()) {
            startup_recordings.append(args[++i]);
            continue;
        }
        if (args[i] == QStringLiteral("--open-panel") && i + 1 < args.size()) {
            open_panel = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--every-nth") && i + 1 < args.size()) {
            const std::string value = args[++i].toStdString();
            if (!parse_u32(value, every_nth)) {
                std::fputs("--every-nth wants a whole number\n", stderr);
                return 2;
            }
            continue;
        }
        if (args[i] == QStringLiteral("--receiver") && i + 1 < args.size()) {
            startup_receivers.append(args[++i]);
            continue;
        }
        if (args[i] == QStringLiteral("--decode") && i + 1 < args.size()) {
            startup_decoder = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--rds")) {
            startup_rds = true;
            continue;
        }
        if (args[i] == QStringLiteral("--signal-decoder")) {
            startup_signal_decoder = true;
            continue;
        }
        if (args[i] == QStringLiteral("--auto-dv")) {
            startup_auto_dv = true;
            continue;
        }
        if (args[i] == QStringLiteral("--auto-voice")) {
            startup_auto_voice = true;
            continue;
        }
        if (args[i] == QStringLiteral("--grab-receivers") && i + 1 < args.size()) {
            grab_receivers = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--grab-main") && i + 1 < args.size()) {
            grab_main = args[++i];
            continue;
        }
        // The grabbed windows' size in logical pixels, WIDTHxHEIGHT, so a
        // smoke run can photograph each of the receiver panel's arrangements.
        if (args[i] == QStringLiteral("--grab-size") && i + 1 < args.size()) {
            const QStringList parts = args[++i].split(QLatin1Char('x'));
            if (parts.size() == 2) {
                grab_size = QSize(parts[0].toInt(), parts[1].toInt());
            }
            continue;
        }
        if (args[i] == QStringLiteral("--palette") && i + 1 < args.size()) {
            palette_query = args[++i];
            palette_wanted = true;
            continue;
        }
        if (args[i] == QStringLiteral("--memories") && i + 1 < args.size()) {
            memories_file = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--panel") && i + 1 < args.size()) {
            open_panel = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--preview-import") && i + 1 < args.size()) {
            preview_import = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--keymap")) {
            keymap_wanted = true;
            continue;
        }
        if (args[i] == QStringLiteral("--frame-stats") && i + 1 < args.size()) {
            frame_stats = args[++i];
            continue;
        }
        if (args[i] == QStringLiteral("--maximise")) {
            maximise = true;
            continue;
        }
        if (args[i] == QStringLiteral("--pair")) {
            pair_window = true;
            continue;
        }
        if (args[i] == QStringLiteral("--show-code")) {
            show_code = true;
            continue;
        }
        if (args[i] == QStringLiteral("--on-top")) {
            on_top = true;
            continue;
        }
        if (args[i] == QStringLiteral("--fake-transcripts")) {
            fake_transcripts = true;
            continue;
        }
        if (args[i] == QStringLiteral("--smoke-seconds")) {
            const std::string value = i + 1 < args.size() ? args[++i].toStdString() : "";
            if (!parse_u32(value, smoke_seconds) || smoke_seconds == 0) {
                std::fputs("--smoke-seconds wants a whole number of seconds\n", stderr);
                return 2;
            }
            continue;
        }
        if (args[i] == QStringLiteral("--help") || args[i] == QStringLiteral("-h")) {
            std::fputs(kUsage, stdout);
            return 0;
        }
        // Anything else that looks like a flag is a mistake, not an address.
        // It used to fall through to positional and be remembered as the
        // engine address, so one mistyped flag broke every later launch.
        if (args[i].startsWith(QLatin1Char('-'))) {
            std::fprintf(stderr, "unknown option %s\n%s", qPrintable(args[i]), kUsage);
            return 2;
        }
        positional.append(args[i]);
    }

    // FREQ:MODE, split at the last colon so a frequency never has to avoid
    // one. The mode is checked by EngineLink against its own list when it is
    // placed, and refused there in the receiver's fault line. Repeatable: the
    // first is the focused receiver and the rest are held in the rack.
    std::vector<std::pair<double, QString>> startup;
    for (const QString& one : startup_receivers) {
        const qsizetype colon = one.lastIndexOf(QLatin1Char(':'));
        const QString frequency = colon < 0 ? one : one.left(colon);
        const QString mode = colon < 0 ? QString() : one.mid(colon + 1);
        const auto parsed = revenant::ui::parse_frequency(frequency.toStdString(),
                                                          revenant::ui::BareNumber::Hertz);
        if (!parsed.has_value()) {
            std::fputs("--receiver wants FREQ:MODE, as 14005000:usb or 145.005M:nfm\n", stderr);
            return 2;
        }
        startup.emplace_back(static_cast<double>(parsed->hertz), mode);
    }
    if (startup_rds && startup_receivers.isEmpty()) {
        std::fputs("--rds needs --receiver, which is the receiver it switches RDS on for\n",
                   stderr);
        return 2;
    }
    if (!grab_receivers.isEmpty() && !smoke) {
        std::fputs("--grab-receivers needs --smoke-seconds, which is the run it ends\n", stderr);
        return 2;
    }
    if (!grab_main.isEmpty() && !smoke) {
        std::fputs("--grab-main needs --smoke-seconds, which is the run it ends\n", stderr);
        return 2;
    }
    if (show_code && !smoke) {
        std::fputs("--show-code needs --smoke-seconds; a pairing code is asked for by hand\n",
                   stderr);
        return 2;
    }
    if (!memories_file.isEmpty() && !smoke) {
        std::fputs("--memories needs --smoke-seconds; a normal run keeps its own list\n", stderr);
        return 2;
    }
    if (palette_wanted && keymap_wanted) {
        std::fputs("--palette and --keymap are two overlays in one place; ask for one\n", stderr);
        return 2;
    }

    // Before anything below writes a setting, probes a port or starts an
    // engine: the pairing window does none of them.
    if (pair_window) {
        return run_pair_window(app, smoke_seconds, show_code, grab_main, grab_size, icon_loaded);
    }

    if (!positional.isEmpty()) {
        address = positional.at(0);
    }
    if (positional.size() > 1) {
        std::uint32_t parsed = 0;
        const std::string value = positional.at(1).toStdString();
        if (!parse_u32(value, parsed) || parsed == 0 || parsed > 65535) {
            std::fputs("the port must be between 1 and 65535\n", stderr);
            return 2;
        }
        port = static_cast<std::uint16_t>(parsed);
    }

    // Written after the parse, so a rejected port is never stored, and
    // written whether or not argv supplied one: rewriting the remembered
    // value with itself costs nothing and keeps this to one line. Not in a
    // smoke run, whose address is CI's and not the operator's.
    if (!smoke) {
        QSettings out;
        out.setValue(settings::kEngineAddress, address);
        out.setValue(settings::kEnginePort, static_cast<unsigned>(port));
    }

    // THE ENGINE, STARTED HERE WHEN NOTHING ELSE WILL. See STARTING THE ENGINE
    // at the top of this file and models/engine_start.h for the rules.
    //
    // DECLARED BEFORE THE LINK ON PURPOSE, so it is destroyed AFTER it. The
    // link's destructor drops its receivers and ends its subscription on the
    // way out, which is a conversation with the engine, and the launcher's
    // destructor is what ends the engine.
    //
    // The facts are gathered cheapest first and the probe last, because the
    // probe is a TCP connect with a wait on it and every development run has
    // no engine beside it to start.
    revenant::ui::EngineLauncher engine_launcher;
    const std::filesystem::path engine_exe =
        std::filesystem::path(QCoreApplication::applicationDirPath().toStdWString()) /
        L"revenant-engine.exe";
    revenant::ui::EngineLaunchFacts launch_facts;
    launch_facts.launchable_address = revenant::ui::is_launchable_address(address.toStdString());
    if (launch_facts.launchable_address) {
        std::error_code ignored;
        launch_facts.engine_beside = std::filesystem::is_regular_file(engine_exe, ignored);
    }
    if (launch_facts.launchable_address && launch_facts.engine_beside) {
        launch_facts.port_answers = revenant::ui::loopback_port_answers(port);
    }
    const bool engine_wanted =
        revenant::ui::plan_engine_launch(launch_facts) == revenant::ui::EngineLaunch::Start;
    // The token file the window reads, handed to the engine when it is not
    // the default, so the two agree on one. engine_link.cpp's resolve_token
    // reads REVENANT_RPC_TOKEN_FILE; the engine reads only its flag.
    // REVENANT_RPC_TOKEN, a token in the environment, has no flag to pass it
    // on with, and a window holding one is talking to an engine started with
    // that token on purpose, which is not this one.
    std::filesystem::path token_file;
    if (const char* named = std::getenv("REVENANT_RPC_TOKEN_FILE"); named != nullptr) {
        token_file = QString::fromLocal8Bit(named).toStdWString();
    }

    // The capture is the operator's setting, and a smoke run's engine is
    // CI's: it never captures, on the rule that a smoke run acts on none of
    // the operator's choices.
    const auto start_engine = [&engine_launcher, &engine_exe, port, &token_file, smoke] {
        revenant::ui::CaptureChoice capture;
        if (!smoke) {
            capture = revenant::ui::CaptureSettings::saved();
        }
        std::string refusal = engine_launcher.start(engine_exe, port, token_file, capture);
        if (refusal.empty()) {
            std::fprintf(stderr, "revenant-ui: started %s as process %u\n",
                         engine_launcher.command_line().c_str(),
                         static_cast<unsigned>(engine_launcher.pid()));
        } else {
            std::fprintf(stderr, "revenant-ui: %s\n", refusal.c_str());
        }
        return refusal;
    };

    std::string engine_refusal;
    if (engine_wanted) {
        engine_refusal = start_engine();
    }

    // Constructed here rather than by QML so the address from argv reaches
    // it, and parented to nothing so its destructor runs before the Qt
    // event loop is gone: it stops the supervisor, ends the subscription and
    // joins the Cap'n Proto loop thread, and all three want a live process
    // around them.
    revenant::ui::EngineLink link;

    // A smoke run draws the detector at its defaults and remembers nothing it
    // is set to, so it neither writes the operator's settings nor sends their
    // threshold to CI's engine. It reopens no remembered radio either and
    // remembers none it opens, for the same reason.
    if (smoke) {
        link.setRememberDetector(false);
        link.setRememberLastSource(false);

        // Nor the speech to text switch: an engine that downloads a 1.6 GB
        // model the first time it goes on is not one to turn on from CI.
        link.setRememberTranscription(false);
    }
    if (fake_transcripts) {
        std::fputs("revenant-ui: --fake-transcripts: feeding test captions, which were never "
                   "on the air\n",
                   stderr);
        link.startFakeTranscripts();
    }

    // Before start(), so the first thing the window says is the truth about
    // the engine it started rather than a pass of "waiting for an engine".
    if (engine_wanted) {
        if (engine_refusal.empty()) {
            link.setEngineStarted(engine_launcher.pid());
        } else {
            link.setEngineStartFailed(QString::fromStdString(engine_refusal));
        }
    }

    // A refused connection is not a startup failure and never was. The
    // engine is often not running yet, and this returns either way: the
    // supervisor goes on trying, and the window comes up saying what it is
    // waiting for. Starting the engine second is a supported order, and so
    // is stopping and restarting it under a running window.
    link.start(address, port, every_nth);

    // Whether the engine this window started is still there. Polled rather
    // than called back, because the launcher's reader thread would otherwise
    // be posting into a link it does not own the lifetime of; the timer is a
    // local declared after the link, so it is gone before the link is. A
    // quarter of a second is well inside how long a person takes to read the
    // sentence it produces, and a poll is a lock and a load.
    QTimer engine_watch;
    engine_watch.setInterval(250);
    QObject::connect(&engine_watch, &QTimer::timeout, &link,
                     [&engine_launcher, &link, &engine_watch] {
                         const auto exit = engine_launcher.exited();
                         if (!exit.has_value()) {
                             return;
                         }
                         engine_watch.stop();
                         const std::string sentence =
                             revenant::ui::engine_exit_sentence(exit->code, exit->tail);
                         std::fprintf(stderr, "revenant-ui: %s\n", sentence.c_str());
                         link.setEngineStartFailed(QString::fromStdString(sentence));
                     });
    if (engine_wanted && engine_refusal.empty()) {
        engine_watch.start();
    }

    // The settings window's capture section. Applying a change to an engine
    // this window started restarts it with the new flags: the engine reads
    // them once, at its start. The watch stops first so the old engine's
    // ending is not reported as a failure, and the link is told a start is
    // under way again, which also reopens the radio used last on the new
    // engine's first connection. An engine this window did not start is left
    // alone; models/capture_choice.h, plan_capture_apply.
    revenant::ui::CaptureSettings capture_settings;
    capture_settings.setEngineOurs(engine_wanted);
    QObject::connect(&capture_settings, &revenant::ui::CaptureSettings::restartWanted, &link,
                     [&engine_watch, &link, &start_engine, &engine_launcher] {
                         engine_watch.stop();
                         const std::string refusal = start_engine();
                         if (!refusal.empty()) {
                             link.setEngineStartFailed(QString::fromStdString(refusal));
                             return;
                         }
                         link.setEngineStarted(engine_launcher.pid());
                         engine_watch.start();
                     });

    if (!startup.empty()) {
        for (std::size_t i = 1; i < startup.size(); ++i) {
            link.addStartupReceiver(startup[i].first, startup[i].second);
        }
        link.setStartupReceiver(startup.front().first, startup.front().second,
                                startup_decoder);
    }
    // The switch is sticky and asks nothing until the pane holds a receiver,
    // so setting it before the receiver is placed is the order the window's
    // own switch would take too.
    // On by default outside a smoke run: the engine serves one user at a
    // time, so a decoder stood up behind the focused wfm receiver is that
    // user's, and RDS is what they want on broadcast FM. It asks nothing until
    // a receiver can carry it. A smoke run keeps it to --rds so its checks
    // stay what they asked for.
    if (startup_rds || !smoke) {
        link.setRdsWanted(true);
    }
    // Not sticky, unlike RDS: the switch is the receiver's and exists once the
    // engine has said a plugin reads its mode. Pressed once, so a decoder that
    // ends by itself stays off with its reason showing.
    if (startup_signal_decoder) {
        QObject::connect(
            &link, &revenant::ui::EngineLink::signalDecoderChanged, &link,
            [&link, pressed = false]() mutable {
                if (!pressed && link.signalDecoderAvailable()) {
                    pressed = true;
                    link.setSignalDecoderOn(true);
                }
            },
            Qt::QueuedConnection);
    }
    if (startup_auto_dv) {
        link.setAutoDv(true);
    }
    if (startup_auto_voice) {
        link.setAutoVoice(true);
    }

    // DECLARED AFTER THE LINK ON PURPOSE, so it is destroyed BEFORE it.
    //
    // The player owns the QAudioSink, and stopping a sink is what joins the
    // thread Qt has pulling through the ring. The ring belongs to the link.
    // The other order leaves that thread reading a ring whose owner is
    // being destroyed, which is a crash on exit that only happens while
    // audio is actually playing.
    revenant::ui::AudioPlayer player(link);

    // Not in a smoke run, which opens no sound card. The listen switch is
    // remembered, so a smoke run against a live engine on a machine whose
    // operator had it on played that engine's receiver through their
    // speakers: found on 2026-09-23 photographing the decode section.
    if (!smoke) {
        player.start();
    }

    // Declared before the QML engine so it is destroyed after it: every
    // display item reports to it, and a render thread can still be finishing
    // a frame while the engine tears the windows down.
    std::unique_ptr<revenant::ui::FrameProbe> frame_probe;
    if (!frame_stats.isEmpty()) {
        frame_probe = std::make_unique<revenant::ui::FrameProbe>(frame_stats, link);
        QObject::connect(&app, &QGuiApplication::aboutToQuit, frame_probe.get(),
                         [probe = frame_probe.get()] { probe->finish(); });
    }

    // The memory file: the user's own in a normal run, migrating the old
    // bookmark list into it the first time. A smoke run reads only what
    // --memories names and writes nothing, on the rule the usage above gives
    // for every other setting. Declared after the link, so it is destroyed
    // first and never holds a reference to a link that has gone.
    revenant::ui::FrequencyManager::Storage memory_storage;
    if (smoke) {
        memory_storage.path = memories_file;
        memory_storage.writable = false;
        memory_storage.migrate = false;
    } else {
        memory_storage.path = revenant::ui::FrequencyManager::defaultPath();
    }
    revenant::ui::FrequencyManager memories(link, memory_storage);
    if (!preview_import.isEmpty()) {
        memories.previewImport(preview_import);
    }

    // The recording section and strip. Keeps its recent list in memory in a
    // smoke run, which writes no settings.
    revenant::ui::RecordingLink recordings(link, address, !smoke);
    if (const QString refused = recordings.openAtStartup(startup_recordings);
        !refused.isEmpty()) {
        std::fprintf(stderr, "%s\n", refused.toLocal8Bit().constData());
    }

    // Where the receivers are, docked or popped out. A smoke run reads and
    // writes none of it and starts docked, except that --grab-receivers pops
    // them out, since that is the window it photographs.
    revenant::ui::ReceiverPlacement placement(!smoke);
    if (!grab_receivers.isEmpty()) {
        placement.setPoppedOut(true);
    }
    QObject::connect(&app, &QGuiApplication::aboutToQuit, &placement,
                     [&placement] { placement.writeDockHeight(); });

    // The tiled layouts; models/pane_layout.h. A smoke run reads and writes
    // none of them, so it photographs the defaults.
    revenant::ui::PaneLayoutStore main_layout(
        QString(revenant::ui::settings::kLayoutMain), revenant::ui::default_main_tree(),
        revenant::ui::main_tree_panes(), !smoke);
    revenant::ui::PaneLayoutStore receiver_layout(
        QString(revenant::ui::settings::kLayoutReceivers), revenant::ui::default_receiver_tree(),
        revenant::ui::receiver_tree_panes(), !smoke);
    QObject::connect(&app, &QGuiApplication::aboutToQuit, &app,
                     [&main_layout, &receiver_layout] {
                         main_layout.commit();
                         receiver_layout.commit();
                     });

    // The settings' Phones and tablets page, which has no use for the engine
    // link. In a smoke run it starts and writes nothing and talks to no gateway
    // but a stand-in's.
    revenant::ui::PhonesLink phones(!smoke);
    if (show_code) {
        phones.pairWhenReady();
    }

    // Before the engine, so it outlives every binding that reads it.
    revenant::ui::HdrOutput hdr_output;

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("receiverPlacement"), &placement);
    engine.rootContext()->setContextProperty(QStringLiteral("mainLayout"), &main_layout);
    engine.rootContext()->setContextProperty(QStringLiteral("receiverLayout"), &receiver_layout);
    engine.rootContext()->setContextProperty(QStringLiteral("engineLink"), &link);
    // The engine owns and deletes the provider; the shelf it reads is shared.
    engine.addImageProvider(QStringLiteral("decoded"),
                            new revenant::ui::DecodedImageProvider(link.decodedImages()->shelf()));
    engine.rootContext()->setContextProperty(QStringLiteral("captureSettings"), &capture_settings);
    engine.rootContext()->setContextProperty(QStringLiteral("audioPlayer"), &player);
    engine.rootContext()->setContextProperty(QStringLiteral("frequencyManager"), &memories);
    engine.rootContext()->setContextProperty(QStringLiteral("recordingLink"), &recordings);
    engine.rootContext()->setContextProperty(QStringLiteral("hdrOutput"), &hdr_output);
    engine.rootContext()->setContextProperty(QStringLiteral("phones"), &phones);

    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreationFailed, &app,
        [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);

    // A smoke run fails on any QML warning, since a binding that throws or a
    // property that does not exist is a window that loads and is wrong. Each
    // one is printed here, because a connection to warnings() takes them over
    // and the engine then stops printing them, which left a failing run
    // saying only how many there were.
    int qml_warnings = 0;
    if (smoke) {
        QObject::connect(&engine, &QQmlApplicationEngine::warnings, &app,
                         [&qml_warnings](const QList<QQmlError>& errors) {
                             qml_warnings += static_cast<int>(errors.size());
                             for (const QQmlError& error : errors) {
                                 std::fprintf(stderr, "smoke: %s\n",
                                              error.toString().toLocal8Bit().constData());
                             }
                         });
    }

    // Before loading, because the main window renders its first frame, and
    // chooses its swapchain format, while it loads. render/hdr_output.h.
    hdr_output.prepare();

    engine.loadFromModule("Revenant", "Main");
    if (engine.rootObjects().isEmpty()) {
        return 1;
    }

    auto* root_window = qobject_cast<QQuickWindow*>(engine.rootObjects().constFirst());
    QObject* commands =
        root_window != nullptr ? root_window->findChild<QObject*>(QStringLiteral("commands"))
                               : nullptr;

    QQuickWindow* receiver_window_item =
        root_window != nullptr ? root_window->findChild<QQuickWindow*>(QStringLiteral("vrxWindow"))
                               : nullptr;

    // The receiver window is presented without waiting for vsync and drawn
    // straight after each main-window frame, because two windows that each
    // wait for vsync hold the one GUI thread through both waits, and the main
    // window missed 16.9% of its frames that way. render/window_pacer.h has
    // the measurements. Here and not later, because the swap interval is read
    // when the window is first shown, and the QML shows it only once the
    // placement below is ready.
    //
    // INSTALLED WHETHER OR NOT THE RECEIVERS ARE POPPED OUT, on purpose. While
    // they are docked the receiver window is hidden and takes no part: a hidden
    // window asks for no frames, so the pacer never holds or draws it. What
    // still acts is the half-refresh hold on the main window's own requests,
    // which is a one-window measure: with the receiver window closed it cut the
    // engine frames the client replaced from 42.4% to 12.8% over 60 s runs,
    // docs/ui-spectrum.md, "Before and after". Taking the pacer out while the
    // receivers are docked would give those back.
    std::unique_ptr<revenant::ui::WindowPacer> pacer;
    if (receiver_window_item != nullptr) {
        if (!revenant::ui::WindowPacer::unthrottle(receiver_window_item)) {
            std::fputs("revenant-ui: the receiver window was shown before its swap interval "
                       "was set, so it waits for vsync\n",
                       stderr);
        }
        pacer = std::make_unique<revenant::ui::WindowPacer>(root_window, receiver_window_item);
    }

    // The other half of prepare() above, now there is a window to watch.
    hdr_output.attach(root_window, &engine);

    if (frame_probe != nullptr && root_window != nullptr) {
        frame_probe->watch(root_window, QStringLiteral("main"));
        frame_probe->watch(receiver_window_item, QStringLiteral("receivers"));
    }
    if (on_top) {
        for (QWindow* window : {static_cast<QWindow*>(root_window),
                                static_cast<QWindow*>(receiver_window_item)}) {
            if (window != nullptr) {
                window->setFlag(Qt::WindowStaysOnTopHint, true);
            }
        }
    }
    if (maximise && root_window != nullptr) {
        root_window->showMaximized();
    }

    // Every handler the key table names has to be in Commands.qml, and only
    // the QML can say whether it is. Checked on every smoke run, which is
    // every CI run, so a key added without its handler fails there.
    if (smoke) {
        QVariant missing;
        if (commands == nullptr ||
            !QMetaObject::invokeMethod(commands, "missingText", Q_RETURN_ARG(QVariant, missing))) {
            std::fputs("smoke: this build of the QML has no Commands to check\n", stderr);
            return 1;
        }
        if (!missing.toString().isEmpty()) {
            std::fprintf(stderr, "smoke: the key table names handlers Commands.qml lacks: %s\n",
                         qPrintable(missing.toString()));
            return 1;
        }
    }

    if ((palette_wanted || keymap_wanted) && commands != nullptr) {
        if (palette_wanted) {
            QMetaObject::invokeMethod(commands, "showPalette",
                                      Q_ARG(QVariant, QVariant(palette_query)));
        } else {
            QMetaObject::invokeMethod(commands, "showKeyMap");
        }
    }

    if (!open_panel.isEmpty() && commands != nullptr) {
        QMetaObject::invokeMethod(commands, "showPanel", Q_ARG(QVariant, QVariant(open_panel)));
    }

    if (smoke) {
        // The receiver window is shown for a grab, with the receivers popped
        // out into it above, and grabbed as the run ends so what it holds is
        // what the whole run decoded. A smoke run restores no geometry, so the
        // window can be shown at once.
        QQuickWindow* receivers = nullptr;
        if (!grab_receivers.isEmpty()) {
            receivers = receiver_window_item;
            if (receivers == nullptr) {
                std::fputs("--grab-receivers: this build of the QML has no receiver window\n",
                           stderr);
                return 1;
            }
        }
        placement.setReady();
        if (grab_size.isValid()) {
            if (receivers != nullptr) {
                receivers->resize(grab_size);
            }
            if (!grab_main.isEmpty() && root_window != nullptr) {
                root_window->resize(grab_size);
            }
        }
        QTimer::singleShot(std::chrono::seconds(smoke_seconds), &app,
                           [receivers, grab_receivers, root_window, grab_main] {
            if (receivers != nullptr) {
                const QImage shot = receivers->grabWindow();
                if (shot.isNull() || !shot.save(grab_receivers)) {
                    std::fprintf(stderr, "--grab-receivers: could not write %s\n",
                                 qPrintable(grab_receivers));
                    QCoreApplication::exit(1);
                    return;
                }
            }
            if (!grab_main.isEmpty()) {
                const QImage shot =
                    root_window != nullptr ? root_window->grabWindow() : QImage();
                if (shot.isNull() || !shot.save(grab_main)) {
                    std::fprintf(stderr, "--grab-main: could not write %s\n",
                                 qPrintable(grab_main));
                    QCoreApplication::exit(1);
                    return;
                }
            }
            QCoreApplication::exit(0);
        });
        const int code = QGuiApplication::exec();
        if (code != 0) {
            return code;
        }
        if (frame_probe != nullptr && !frame_probe->written()) {
            return 1;
        }
        if (qml_warnings > 0) {
            std::fprintf(stderr, "smoke: %d QML warning(s)\n", qml_warnings);
            return 1;
        }
        if (!icon_loaded) {
            std::fputs("smoke: the application icon did not load\n", stderr);
            return 1;
        }
        std::fputs("smoke: loaded and ran without a QML warning\n", stderr);
        return 0;
    }

    // Both windows' places, remembered between launches. See remember_window.
    // The main window is the root object and the receiver window is found by
    // name inside it; a build of the QML without one is simply not restored.
    //
    // WHETHER THE RECEIVER WINDOW IS SHOWN IS NOT DECIDED HERE any more. It is
    // shown exactly while the receivers are popped out, which is the
    // placement's to say, and the QML shows it once the placement is ready
    // below. Its geometry is restored here first so it opens where it was.
    // A maximised receiver window comes back maximised only when it is coming
    // back at all. WHAT THIS USED TO READ: the receiver window's WindowKeys
    // carried settings::kVrxWindowOpen, and this call showed or hid it.
    static RememberedWindow main_window;
    static RememberedWindow receiver_window;
    if (auto* window = qobject_cast<QWindow*>(engine.rootObjects().constFirst())) {
        remember_window(app, window, store,
                        WindowKeys{settings::kWindowGeometry, settings::kWindowVisibility, {}},
                        main_window);
        if (auto* receivers = window->findChild<QWindow*>(QStringLiteral("vrxWindow"))) {
            receiver_window.open = placement.poppedOut() && placement.shown();
            remember_window(app, receivers, store,
                            WindowKeys{settings::kVrxWindowGeometry,
                                       settings::kVrxWindowVisibility, {}},
                            receiver_window);
        }
    }
    placement.setReady();

    const int code = QGuiApplication::exec();
    if (code == 0 && frame_probe != nullptr && !frame_probe->written()) {
        return 1;
    }
    return code;
}
