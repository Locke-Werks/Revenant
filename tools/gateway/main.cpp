// revenant-gateway: the engine's front for paired clients on the local network
// or ZeroTier. docs/gateway-protocol.md is what it speaks.
//
// Runs with no window until it is told to stop. The desktop's Phones and tablets
// page starts it, or sign-in does when that is switched on there. It costs
// nothing until a client connects: the engine is started from beside this
// executable only when one wants it and none answers, and stopped again when
// nobody has held it for a while.

#include <kj/async-io.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "models/recording_folder.h"
#include "tools/gateway/admin_wire.h"
#include "tools/gateway/base/desktop_settings.h"
#include "tools/gateway/base/host.h"
#include "tools/gateway/base/protocol.h"
#include "tools/gateway/firewall.h"
#include "tools/gateway/hub.h"
#include "tools/gateway/network_list.h"
#include "tools/gateway/parts/library/part.h"
#include "tools/gateway/parts/memories/part.h"
#include "tools/gateway/parts/parts.h"
#include "tools/gateway/phones.h"
#include "tools/gateway/server.h"
#include "tools/gateway/settings.h"
#include "tools/gateway/web_gateway_removal.h"

namespace {

using namespace revenant::gateway;
using namespace std::chrono_literals;

constexpr char kVersion[] = REVENANT_GATEWAY_VERSION;

struct Options {
    std::uint16_t port = kGatewayPort;
    std::string engine_host = "127.0.0.1";
    std::uint16_t engine_port = 17690;
    std::filesystem::path state_dir;
    std::filesystem::path token_file;
    std::wstring pipe;
    bool loopback = false;
    bool desktop = true;
    std::filesystem::path memories;
    std::filesystem::path recording;
    HubTiming timing;
};

void usage()
{
    std::puts(
        "usage: revenant-gateway [options]\n"
        "       revenant-gateway --stop\n"
        "       revenant-gateway networks [add|remove NETWORK]\n"
        "       revenant-gateway firewall add [NETWORK...]|remove\n"
        "       revenant-gateway sign-in off\n"
        "       revenant-gateway remove-web-gateway\n"
        "  --port N            TCP port (default 17702)\n"
        "  --engine HOST:PORT  the engine (default 127.0.0.1:17690)\n"
        "  --token-file PATH   the engine's token (default: the engine's own)\n"
        "  --state-dir DIR     key, paired devices and log\n"
        "                      (default %LOCALAPPDATA%\\Revenant\\gateway)\n"
        "  --stop              ask every running gateway to exit, waiting up to 10 s,\n"
        "                      and the web gateway of an earlier version the same way\n"
        "  networks            the further private networks that may connect\n"
        "  networks add N      let phones in from one more, such as 10.20.0.0/16\n"
        "  networks remove N   no longer let them in from it\n"
        "  firewall add        write the inbound rules, for the further networks named\n"
        "                      too, else for those they have; needs elevation\n"
        "  firewall remove     take them away; needs elevation\n"
        "  sign-in off         do not start at this user's sign-in\n"
        "  remove-web-gateway  clear away what an earlier version installed for the\n"
        "                      phone's web page; needs elevation\n"
        "for tests:\n"
        "  --listen-loopback   listen on 127.0.0.1 and nothing else, and leave the\n"
        "                      firewall and the adapters unread\n"
        "  --admin-pipe NAME   the local pipe's name\n"
        "  --no-desktop        do not read the desktop's settings or its last radio\n"
        "  --memories PATH     this memories file and not the desktop's\n"
        "  --recording PATH    as if this were the only recording the desktop had\n"
        "                      opened, with nothing typed; needs --no-desktop\n"
        "  --linger-ms N       how long a dropped client keeps the radio\n"
        "  --ended-linger-ms N the same for one whose app has ended, at most the above\n"
        "  --stalled-ms N      how long a client may take nothing that waits for it");
}

[[nodiscard]] std::filesystem::path this_program()
{
    std::wstring buffer(MAX_PATH, L'\0');
    while (true) {
        const DWORD length =
            GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length < buffer.size()) {
            buffer.resize(length);
            return buffer;
        }
        buffer.resize(buffer.size() * 2);
    }
}

[[nodiscard]] std::string utf8(const std::wstring& text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

[[nodiscard]] std::wstring wide(std::string_view text)
{
    const int size = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

[[nodiscard]] std::string computer_name()
{
    DWORD size = 0;
    GetComputerNameExW(ComputerNameDnsHostname, nullptr, &size);
    std::wstring name(size, L'\0');
    if (size == 0 || GetComputerNameExW(ComputerNameDnsHostname, name.data(), &size) == 0) {
        return "this computer";
    }
    name.resize(size);
    return utf8(name);
}

[[nodiscard]] std::filesystem::path default_state_dir()
{
    wchar_t* local = nullptr;
    std::size_t length = 0;
    std::filesystem::path base = ".";
    if (_wdupenv_s(&local, &length, L"LOCALAPPDATA") == 0 && local != nullptr) {
        base = local;
        std::free(local);
    }
    return base / "Revenant" / "gateway";
}

[[nodiscard]] std::optional<std::uint32_t> number(std::string_view text, std::uint32_t most)
{
    std::uint32_t out = 0;
    if (text.empty() || text.size() > 9) {
        return std::nullopt;
    }
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        out = out * 10 + static_cast<std::uint32_t>(c - '0');
    }
    return out <= most ? std::optional(out) : std::nullopt;
}

// Nothing, or the exit code to leave with.
[[nodiscard]] std::optional<int> parse(int argc, char** argv, Options& options)
{
    const auto wrong = [](std::string_view what) {
        std::fprintf(stderr, "revenant-gateway: %.*s\n", static_cast<int>(what.size()),
                     what.data());
        usage();
        return 2;
    };
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        }
        if (arg == "--listen-loopback") {
            options.loopback = true;
            continue;
        }
        if (arg == "--no-desktop") {
            options.desktop = false;
            continue;
        }
        if (i + 1 >= argc) {
            return wrong(std::string(arg) + " is unknown or needs a value");
        }
        const std::string_view value = argv[++i];
        if (arg == "--port") {
            const auto port = number(value, 65535);
            if (!port) {
                return wrong("--port is not a port number");
            }
            options.port = static_cast<std::uint16_t>(*port);
        } else if (arg == "--engine") {
            const auto colon = value.rfind(':');
            const auto port = colon == std::string_view::npos
                                  ? std::nullopt
                                  : number(value.substr(colon + 1), 65535);
            if (!port || *port == 0 || colon == 0) {
                return wrong("--engine must be HOST:PORT");
            }
            options.engine_host = value.substr(0, colon);
            options.engine_port = static_cast<std::uint16_t>(*port);
        } else if (arg == "--state-dir") {
            options.state_dir = wide(value);
        } else if (arg == "--token-file") {
            options.token_file = wide(value);
        } else if (arg == "--memories") {
            options.memories = wide(value);
        } else if (arg == "--recording") {
            options.recording = wide(value);
            if (!options.recording.is_absolute()) {
                return wrong("--recording must be a full path");
            }
        } else if (arg == "--admin-pipe") {
            options.pipe = wide(value);
        } else if (arg == "--stalled-ms") {
            const auto ms = number(value, 600'000);
            if (!ms) {
                return wrong("--stalled-ms is not a count");
            }
            options.timing.stalled = std::chrono::milliseconds(*ms);
        } else if (arg == "--linger-ms") {
            const auto ms = number(value, 600'000);
            if (!ms) {
                return wrong("--linger-ms is not a count");
            }
            options.timing.linger = options.timing.linger_with_sound =
                std::chrono::milliseconds(*ms);
        } else if (arg == "--ended-linger-ms") {
            const auto ms = number(value, 600'000);
            if (!ms) {
                return wrong("--ended-linger-ms is not a count");
            }
            options.timing.linger_ended = std::chrono::milliseconds(*ms);
        } else {
            return wrong("unknown option " + std::string(arg));
        }
    }
    if (options.desktop && !options.recording.empty()) {
        return wrong("--recording needs --no-desktop");
    }
    return std::nullopt;
}

// No desktop, except that `recording` is the one it opened last. The rest of
// what it stores is absent, and nothing can be written.
[[nodiscard]] LibraryConfig library_of(const std::filesystem::path& recording)
{
    LibraryConfig out;
    if (!recording.empty()) {
        base::JsonObject entry;
        entry.add_string(revenant::ui::kRecentPathKey, utf8(recording.wstring()));
        out.read = [recent = "[" + entry.str() + "]"](std::string_view group,
                                                     std::string_view name) {
            return group == "recordings" && name == "recent" ? std::optional(recent)
                                                             : std::nullopt;
        };
    }
    return out;
}

// Removes the value the desktop's switch writes. The uninstaller runs it as the
// person who is uninstalling. There is no "on": that switch is the only thing
// that turns it on.
[[nodiscard]] int sign_in_off()
{
    const LSTATUS result = RegDeleteKeyValueW(
        HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", kRunValue);
    if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND) {
        std::fprintf(stderr, "revenant-gateway: the sign-in entry could not be removed (%ld)\n",
                     static_cast<long>(result));
        return 1;
    }
    return 0;
}

// Both, whatever became of the first: an upgrade from a version that had the
// phone's web page may find either running, or both.
[[nodiscard]] int stop_gateways()
{
    const int paired =
        base::stop_running_gateways(10s, base::kStopEventPrefix, base::kGatewayImage);
    const int web = base::stop_running_gateways(10s, base::kWebGatewayStopEventPrefix,
                                                base::kWebGatewayImage);
    return paired != 0 || web != 0 ? 1 : 0;
}

[[nodiscard]] int firewall_verb(const std::string& verb, std::span<char* const> named)
{
    std::vector<PrivateNetwork> further;
    for (const char* text : named) {
        const ParsedNetwork parsed = parse_private_network(text);
        if (!parsed.network) {
            std::fprintf(stderr, "revenant-gateway: %s: %s\n", text, parsed.problem.c_str());
            return 2;
        }
        further.push_back(*parsed.network);
    }
    const auto adapters = read_adapters();
    auto firewall = windows_firewall();
    if (!adapters || !firewall) {
        std::fprintf(stderr, "revenant-gateway: %s\n",
                     (adapters ? firewall.error() : adapters.error()).message.c_str());
        return 1;
    }
    return firewall_command(verb, utf8(this_program().wstring()), kGatewayPort, **firewall,
                            *adapters, further);
}

// The engine this gateway starts, with a way to end it from another thread than
// the link's. The link sees that it is gone and starts it again for whoever
// still wants it.
class EngineHandle {
public:
    explicit EngineHandle(std::shared_ptr<EngineCapture> capture) : capture_(std::move(capture)) {}

    void stop()
    {
        const std::lock_guard lock(mutex_);
        launcher_.stop();
    }
    // Ends it behind the link's back. A stopped launcher says it has no exit to
    // report, which the link reads as an engine still running, so this says it.
    void end_for_restart()
    {
        stop();
        ended_ = true;
    }

    class Process final : public base::EngineProcess {
    public:
        explicit Process(std::shared_ptr<EngineHandle> handle) : handle_(std::move(handle)) {}
        std::string start(const std::filesystem::path& exe, std::uint16_t port,
                          const std::filesystem::path& token_file,
                          const revenant::launch::CaptureChoice& /*capture*/) override
        {
            const std::lock_guard lock(handle_->mutex_);
            handle_->ended_ = false;
            return handle_->launcher_.start(exe, port, token_file, handle_->capture_->next());
        }
        void stop() override { handle_->stop(); }
        std::optional<revenant::launch::EngineLauncher::Exit> exited() const override
        {
            if (handle_->ended_) {
                return revenant::launch::EngineLauncher::Exit{};
            }
            return handle_->launcher_.exited();
        }

    private:
        std::shared_ptr<EngineHandle> handle_;
    };

private:
    std::mutex mutex_;
    revenant::launch::EngineLauncher launcher_;
    // Read at each start, so what a client set is in force after restartEngine.
    std::shared_ptr<EngineCapture> capture_;
    std::atomic<bool> ended_ = false;
};

[[nodiscard]] kj::Promise<void> keep_time(kj::Timer& timer, Hub& hub, Phones& phones,
                                          const std::function<void()>& every_five_seconds,
                                          int until_retry)
{
    const auto next = hub.tick(std::chrono::steady_clock::now());
    phones.tick();
    until_retry -= static_cast<int>(next.count());
    if (until_retry <= 0) {
        every_five_seconds();
        until_retry = 5'000;
    }
    return timer.afterDelay(next.count() * kj::MILLISECONDS)
        .then([&timer, &hub, &phones, &every_five_seconds, until_retry] {
            return keep_time(timer, hub, phones, every_five_seconds, until_retry);
        });
}

[[nodiscard]] int run(const Options& options)
{
    auto identity = load_or_make_identity(options.state_dir);
    if (!identity) {
        std::fprintf(stderr, "revenant-gateway: %s\n", identity.error().message.c_str());
        return 1;
    }
    std::string lost;
    auto devices = DeviceStore::open(options.state_dir, &lost);
    if (!devices) {
        std::fprintf(stderr, "revenant-gateway: %s\n", devices.error().message.c_str());
        return 1;
    }
    if (!lost.empty()) {
        std::fprintf(stderr, "revenant-gateway: starting with no paired devices: %s\n",
                     lost.c_str());
    }
    const auto tls = TlsServerContext::create(*identity);
    if (!tls) {
        std::fprintf(stderr, "revenant-gateway: %s\n", tls.error().message.c_str());
        return 1;
    }

    auto io = kj::setupAsyncIo();
    // Destroyed in reverse, which is the one order that works: the pipe and the
    // threads that post, the connections, the hub they belong to, the link the
    // hub waits in, and the loop everything posts to.
    Loop loop;
    PairingCode code;
    std::unique_ptr<base::EngineLink> link;
    std::unique_ptr<Hub> hub;
    std::unique_ptr<Server> server;
    std::unique_ptr<Phones> phones;
    std::unique_ptr<LocalAdmin> admin;
    std::unique_ptr<Worker> machine;
    std::unique_ptr<NetworkWatch> watch;

    LibraryConfig library =
        options.desktop ? desktop_library() : library_of(options.recording);
    const auto capture = std::make_shared<EngineCapture>(
        library, options.desktop ? base::registry_desktop_reader() : base::DesktopValueReader());
    library.running = [capture, &link]() -> std::optional<revenant::launch::CaptureChoice> {
        return link->owns_engine() ? capture->running() : std::nullopt;
    };
    MemoriesConfig memories;
    if (!options.memories.empty()) {
        memories.path = options.memories;
    } else if (options.desktop) {
        memories.path = revenant::ui::default_memory_path();
    }
    memories.log = [](const std::string& line) {
        std::fprintf(stderr, "revenant-gateway: %s\n", line.c_str());
    };
    const auto engine = std::make_shared<EngineHandle>(capture);
    base::EngineLinkConfig link_config;
    link_config.address = options.engine_host;
    link_config.port = options.engine_port;
    link_config.token_path = options.token_file;
    link_config.engine_exe = this_program().parent_path() / "revenant-engine.exe";
    link_config.on_demand = true;
    link_config.reopen = [&hub](revenant::rpc::Client& client) { hub->reopen(client); };
    link_config.make_process = [engine] { return std::make_unique<EngineHandle::Process>(engine); };
    link = std::make_unique<base::EngineLink>(link_config);

    RadioConfig radio;
    radio.connect = [&link](revenant::rpc::LoginMode mode, const std::string& holder) {
        return link->phone_session(mode, holder);
    };
    radio.observe = [&link] {
        return link->new_session(revenant::rpc::LoginMode::Observe, "revenant-gateway");
    };
    radio.owns_engine = [&link] { return link->owns_engine(); };
    radio.restart_engine = [engine] { engine->end_for_restart(); };
    radio.attend = [&link](bool connected) { link->attend(connected); };
    radio.end_engine = [&link](std::string holder, std::function<void(base::EngineEnd)> done) {
        link->end_engine(std::move(holder), std::move(done));
    };
    radio.choose_high_rate_audio = [capture](std::optional<bool> own) {
        capture->choose_high_rate_audio(own);
    };
    radio.high_rate_audio = [capture, &link]() -> std::optional<bool> {
        const auto running = link->owns_engine() ? capture->running() : std::nullopt;
        return running ? std::optional(running->audio_rate == kHighAudioRate) : std::nullopt;
    };
    DesktopReaders desktop;
    if (options.desktop) {
        desktop.display = base::registry_display_reader();
        desktop.audio = base::registry_audio_reader();
        desktop.settings = base::registry_desktop_reader();
        radio.first_source = [] {
            return base::read_desktop_settings(base::registry_desktop_reader())
                .last_source.value_or("");
        };
    } else {
        const auto nothing = [](std::string_view) { return std::optional<std::string>(); };
        desktop.display = nothing;
        desktop.audio = nothing;
    }
    hub = std::make_unique<Hub>(std::move(radio), options.timing, **devices, std::move(desktop),
                                [&loop](std::function<void()> task) {
                                    loop.post(std::move(task));
                                },
                                make_parts(std::move(library), std::move(memories)));
    link->on_state([&loop, &hub](base::LinkState state, std::string detail) {
        loop.post([&hub, state, detail = std::move(detail)] { hub->on_link(state, detail); });
    });

    const std::string computer = computer_name();
    server = std::make_unique<Server>(
        io, ServerConfig{.port = options.port, .computer = computer, .version = kVersion}, *tls,
        identity->fingerprint, code, **devices, *hub, loop);

    const NetworkList networks(options.state_dir, options.loopback);
    server->allow(networks.read());

    // Adapters and firewall are read through COM, which takes its time.
    machine = std::make_unique<Worker>();
    const std::string program = utf8(this_program().wstring());
    bool stopping = false;
    const auto read_machine = [&, program] {
        if (options.loopback) {
            loop.post([&] { phones->set_firewall({.state = {.lan = true}, .error = {}}); });
            return;
        }
        machine->post([&, program] {
            const auto adapters = read_adapters();
            if (!adapters) {
                std::fprintf(stderr, "revenant-gateway: %s\n", adapters.error().message.c_str());
            }
            const std::vector<Adapter> known = adapters.value_or(std::vector<Adapter>{});
            FirewallAnswer answer;
            if (auto firewall = windows_firewall(); !firewall) {
                answer.error = firewall.error().message;
            } else if (const auto state =
                           check_rules(**firewall, program, kGatewayPort, known,
                                       networks.read())) {
                answer.state = *state;
            } else {
                answer.error = state.error().message;
            }
            loop.post([&, read = adapters.has_value(), addresses = eligible_addresses(known),
                       answer] {
                if (read && !stopping) {
                    server->listen(addresses);
                }
                phones->set_firewall(answer);
            });
        });
    };

    PhonesConfig phones_config{.version = kVersion,
                               .computer = computer,
                               .fingerprint = identity->fingerprint,
                               .listening = [&] { return server->listening(); },
                               .port = [&] { return server->port(); },
                               .read_firewall = read_machine,
                               .networks = [&] { return server->allowed(); },
                               .change_network = [&](bool add, const std::string& network) {
                                   auto done = add ? networks.add(network)
                                                   : networks.remove(network);
                                   server->allow(networks.read());
                                   read_machine();
                                   return done;
                               }};
    phones = std::make_unique<Phones>(
        std::move(phones_config), **devices, code, *hub, loop,
        [&admin](AdminClientId client, std::string text) {
            if (admin) {
                admin->send(client, std::move(text));
            }
        });
    server->on_paired([&](const Device& device) { phones->paired(device); });
    const auto changed = [&] { loop.post([&] { phones->changed(); }); };
    hub->on_change(changed);
    (*devices)->on_change(changed);

    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const std::wstring pipe =
        options.pipe.empty() ? admin_pipe_name(session, options.port) : options.pipe;
    if (auto started = LocalAdmin::start(pipe, *phones)) {
        admin = std::move(*started);
    } else {
        // Paired clients still work. Only pairing another needs the pipe.
        std::fprintf(stderr, "revenant-gateway: %s\n", started.error().message.c_str());
    }

    if (options.loopback) {
        // Only 127.0.0.1 itself, so another address of 127.0.0.0/8 is a peer from
        // elsewhere, as a test of the further networks needs.
        server->listen({{.address = 0x7F000001, .prefix = 32, .network = NetworkKind::Lan}});
        if (server->listening().empty()) {
            return 1;
        }
        read_machine();
    } else {
        watch = std::make_unique<NetworkWatch>(read_machine);
    }
    link->start();

    auto stop = kj::newPromiseAndCrossThreadFulfiller<void>();
    auto* fulfiller = stop.fulfiller.get();
    const base::StopWatch stop_watch(
        [fulfiller] {
            std::printf("asked to stop: exiting\n");
            fulfiller->fulfill();
        });
    if (!stop_watch.watching()) {
        std::fprintf(stderr, "revenant-gateway: cannot watch for --stop; an upgrade will find "
                             "this gateway running\n");
    }

    kj::Timer& timer = io.provider->getTimer();
    {
        auto running = loop.run().eagerlyEvaluate(nullptr);
        const std::function<void()> look_again = [&] {
            // On loopback it only repeats what has just worked.
            server->retry();
            // `networks add` in another process changes the file and tells
            // nobody.
            if (auto now = networks.read(); now != server->allowed()) {
                server->allow(std::move(now));
                read_machine();
            }
        };
        auto ticking =
            keep_time(timer, *hub, *phones, look_again, 5'000).eagerlyEvaluate(nullptr);
        stop.promise.exclusiveJoin(running.exclusiveJoin(kj::mv(ticking))).wait(io.waitScope);
    }
    // Every client hears that this is the end before it is.
    watch.reset();
    stopping = true;
    server->listen({});
    hub->stop();
    loop.run()
        .exclusiveJoin(server->drained())
        .exclusiveJoin(timer.afterDelay(1500 * kj::MILLISECONDS))
        .wait(io.waitScope);

    loop.close();
    machine.reset();
    admin.reset();
    phones.reset();
    server.reset();
    link->cancel_waits();
    hub->join();
    hub.reset();
    link.reset();
    (*devices)->flush();
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    // Before the log: the installer runs these, elevated or not, and the log
    // belongs to the gateway that is running.
    const std::string_view first = argc > 1 ? argv[1] : "";
    if (argc == 2 && first == "--stop") {
        return stop_gateways();
    }
    if (argc == 2 && first == "remove-web-gateway") {
        return remove_web_gateway(installed_web_gateway(this_program().parent_path()));
    }
    if (first == "networks") {
        base::attach_terminal();
        const std::vector<std::string> words(argv + 2, argv + argc);
        return networks_command(words, NetworkList(default_state_dir()));
    }
    if (argc >= 3 && first == "firewall") {
        return firewall_verb(argv[2], std::span(argv + 3, argv + argc));
    }
    if (argc == 3 && first == "sign-in" && std::string_view(argv[2]) == "off") {
        return sign_in_off();
    }

    Options options;
    options.state_dir = default_state_dir();
    if (const auto code = parse(argc, argv, options)) {
        return *code;
    }
    const base::OutputTee tee(options.state_dir / "gateway.log");
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::printf("---- revenant-gateway %s started %04u-%02u-%02u %02u:%02u:%02u, pid %lu\n",
                kVersion, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
                GetCurrentProcessId());

    // One for each sign-in session and port. Port 0 is any port, and two of
    // those never meet.
    std::unique_ptr<base::SingleInstance> instance;
    if (options.port != 0) {
        instance = base::SingleInstance::acquire("Local\\Revenant-gateway-" +
                                                    std::to_string(options.port));
        if (!instance) {
            std::printf("already running in this session on port %u; this copy exits\n",
                        static_cast<unsigned>(options.port));
            return 0;
        }
    }
    try {
        return run(options);
    } catch (const kj::Exception& e) {
        std::fprintf(stderr, "revenant-gateway: %s\n", e.getDescription().cStr());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "revenant-gateway: %s\n", e.what());
    }
    return 1;
}
