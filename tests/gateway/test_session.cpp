// revenant-gateway end to end: a real revenant-engine on a synthetic source, a
// real revenant-gateway in front of it on 127.0.0.1, the desktop played by a
// client of the local pipe and the phone by the test client.
//
// Every path, port and pipe name is the case's own, and the gateway is told not
// to read the desktop's settings, so nothing here touches what the user has.
// There is no revenant-engine.exe beside revenant-gateway.exe in the build tree,
// so the gateway cannot start one that would open a radio.
//
// The source is one CW emitter 100 kHz above the centre, in a window of 100 Hz,
// so that a cw receiver there hears it. It runs at the speed of time, because
// the sound does.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <kj/async-io.h>

#include "core/rpc/client.h"
#include "core/rpc/token.h"
#include "tests/gateway/client/test_client.h"
#include "tools/gateway/base/host.h"
#include "tools/gateway/network_list.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>

using namespace revenant::gateway;
using namespace revenant::gateway::test;
using namespace std::chrono_literals;
namespace rpc = revenant::rpc;

namespace {

constexpr std::string_view kScene =
    "synthetic:wideband?rate=2400032&emitters=1&modes=cw&span_low=99950&span_high=100050&seed=4";
constexpr double kCarrierHz = 100'000;
constexpr auto kStartup = 60s;
constexpr Millis kSoon{10'000};

[[nodiscard]] std::string slurp(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

[[nodiscard]] std::string unique_name()
{
    static std::atomic<unsigned> counter{0};
    return std::to_string(GetCurrentProcessId()) + "-" +
           std::to_string(Clock::now().time_since_epoch().count()) + "-" +
           std::to_string(counter.fetch_add(1));
}

// Every child is in it, and dies with this process however that ends.
[[nodiscard]] HANDLE job()
{
    static const HANDLE handle = [] {
        HANDLE created = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(created, JobObjectExtendedLimitInformation, &limits,
                                sizeof limits);
        return created;
    }();
    return handle;
}

class Child {
public:
    Child(const std::filesystem::path& exe, const std::vector<std::string>& args,
          std::filesystem::path out)
        : out_(std::move(out))
    {
        std::wstring command = L"\"" + exe.wstring() + L"\"";
        for (const auto& arg : args) {
            command += L" \"" + std::wstring(arg.begin(), arg.end()) + L"\"";
        }
        SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
        HANDLE file = CreateFileW(out_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = startup.hStdError = file;
        PROCESS_INFORMATION info{};
        const BOOL created =
            CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &info);
        CloseHandle(file);
        REQUIRE(created != 0);
        AssignProcessToJobObject(job(), info.hProcess);
        ResumeThread(info.hThread);
        CloseHandle(info.hThread);
        process_ = info.hProcess;
        pid = info.dwProcessId;
    }
    ~Child()
    {
        TerminateProcess(process_, 1);
        WaitForSingleObject(process_, 10'000);
        CloseHandle(process_);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    [[nodiscard]] std::string output() const { return slurp(out_); }
    [[nodiscard]] bool ended(Millis within) const
    {
        return WaitForSingleObject(process_, static_cast<DWORD>(within.count())) == WAIT_OBJECT_0;
    }
    [[nodiscard]] std::optional<std::uint16_t> port(const std::regex& pattern) const
    {
        const auto deadline = Clock::now() + kStartup;
        while (Clock::now() < deadline) {
            const std::string text = output();
            std::smatch match;
            if (std::regex_search(text, match, pattern)) {
                return static_cast<std::uint16_t>(std::stoul(match[1].str()));
            }
            if (ended(20ms)) {
                break;
            }
        }
        return std::nullopt;
    }

    std::uint32_t pid = 0;

private:
    HANDLE process_ = nullptr;
    std::filesystem::path out_;
};

// The desktop's end of the local pipe.
class Desktop {
public:
    explicit Desktop(const std::string& pipe)
    {
        const auto deadline = Clock::now() + kSoon;
        while (pipe_ == INVALID_HANDLE_VALUE && Clock::now() < deadline) {
            pipe_ = CreateFileA(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                nullptr);
            if (pipe_ == INVALID_HANDLE_VALUE) {
                Sleep(20);
            }
        }
        REQUIRE(pipe_ != INVALID_HANDLE_VALUE);
    }
    ~Desktop() { CloseHandle(pipe_); }
    Desktop(const Desktop&) = delete;
    Desktop& operator=(const Desktop&) = delete;

    // The reply's result, or missing when it was refused.
    [[nodiscard]] Json call(const std::string& op, const std::string& more = {})
    {
        const std::uint64_t id = ++last_;
        const std::string line =
            R"({"id":)" + std::to_string(id) + R"(,"op":")" + op + "\"" + more + "}\n";
        DWORD written = 0;
        REQUIRE(WriteFile(pipe_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr));
        const auto reply =
            wait([id](const Json& j) { return j.get("id").integer() == std::int64_t(id); });
        REQUIRE(reply.exists());
        error = reply.get("error").string();
        return reply.get("result");
    }
    [[nodiscard]] Json event(const std::string& name,
                             const std::function<bool(const Json&)>& accept = {})
    {
        return wait([&](const Json& j) {
            return j.get("event").string() == name && (!accept || accept(j));
        });
    }

    std::string error;

private:
    // Everything read is kept, so an event that came before it was asked for is
    // still found.
    [[nodiscard]] Json wait(const std::function<bool(const Json&)>& accept)
    {
        const auto deadline = Clock::now() + kSoon;
        std::size_t looked = 0;
        while (true) {
            for (; looked < seen_.size(); ++looked) {
                if (accept(seen_[looked])) {
                    const Json found = seen_[looked];
                    seen_.erase(seen_.begin() + static_cast<std::ptrdiff_t>(looked));
                    return found;
                }
            }
            DWORD waiting = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &waiting, nullptr) ||
                Clock::now() > deadline) {
                return {};
            }
            if (waiting == 0) {
                Sleep(5);
                continue;
            }
            std::string part(waiting, '\0');
            DWORD got = 0;
            if (!ReadFile(pipe_, part.data(), waiting, &got, nullptr)) {
                return {};
            }
            partial_.append(part, 0, got);
            for (auto end = partial_.find('\n'); end != std::string::npos;
                 end = partial_.find('\n')) {
                auto parsed = Json::parse(partial_.substr(0, end));
                REQUIRE(parsed.has_value());
                seen_.push_back(*parsed);
                partial_.erase(0, end + 1);
            }
        }
    }

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::uint64_t last_ = 0;
    std::string partial_;
    std::vector<Json> seen_;
};

// Where recordings for tests/gateway/fixtures/sessions go when somebody asks for
// them, by running this with REVENANT_RECORD_SESSIONS set to a folder.
[[nodiscard]] std::optional<std::filesystem::path> recording(const std::string& name)
{
    char* folder = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&folder, &length, "REVENANT_RECORD_SESSIONS") != 0 || folder == nullptr) {
        return std::nullopt;
    }
    const std::filesystem::path path = std::filesystem::path(folder) / (name + ".jsonl");
    std::free(folder);
    return path;
}

struct TempDir {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("revenant-gateway-e2e-" + unique_name());
    TempDir() { std::filesystem::create_directories(path); }
    ~TempDir()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

// A device that has paired, and what it needs to come back.
struct Phone {
    SigningKey key = SigningKey::generate();
    std::string id;
    std::string resume;
    std::unique_ptr<TestClient> client;

    TestClient* operator->() const { return client.get(); }
};

class Rig {
public:
    // `own_engine` leaves the engine to the gateway, which starts it from beside
    // itself with nothing open.
    explicit Rig(std::vector<std::string> options = {}, bool own_engine = false,
                 std::string_view scene = kScene)
        : options_(std::move(options)), scene_(scene)
    {
        std::filesystem::path program = REVENANT_GATEWAY_EXE;
        if (own_engine) {
            const auto beside = dir_.path / "bin";
            std::filesystem::create_directories(beside);
            std::filesystem::copy_file(REVENANT_ENGINE_EXE, beside / "revenant-engine.exe");
            std::filesystem::copy_file(program, beside / "revenant-gateway.exe");
            program = beside / "revenant-gateway.exe";
            engine_port = free_port();
        } else {
            start_engine();
        }
        std::vector<std::string> args = {"--port", "0", "--listen-loopback", "--no-desktop",
                                         "--engine", "127.0.0.1:" + std::to_string(engine_port),
                                         "--token-file", (dir_.path / "token").string(),
                                         "--state-dir", (dir_.path / "state").string(),
                                         "--memories", (dir_.path / "memories.json").string(),
                                         "--admin-pipe", pipe_};
        args.insert(args.end(), options_.begin(), options_.end());
        gateway = std::make_unique<Child>(program, args, dir_.path / "gateway.out");
        const auto port = gateway->port(std::regex(R"(listening on 127\.0\.0\.1 port (\d+))"));
        INFO(gateway->output());
        REQUIRE(port.has_value());
        gateway_port = *port;
        desktop = std::make_unique<Desktop>(pipe_);
    }
    ~Rig()
    {
        desktop.reset();
        gateway.reset();
        engine.reset();
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    // On the port it had before, once it has had one.
    void start_engine()
    {
        const auto deadline = Clock::now() + kStartup;
        while (true) {
            engine = std::make_unique<Child>(
                REVENANT_ENGINE_EXE,
                std::vector<std::string>{scene_, "--gpu", "-1", "--block-samples",
                                         "16384", "--pace", "1", "--quiet", "--port",
                                         std::to_string(engine_port), "--token-file",
                                         (dir_.path / "token").string()},
                dir_.path / ("engine-" + std::to_string(++engines_) + ".out"));
            if (const auto got =
                    engine->port(std::regex(R"(listening on 127\.0\.0\.1:(\d+))"))) {
                engine_port = *got;
                return;
            }
            INFO(engine->output());
            REQUIRE((engine_port != 0 && Clock::now() < deadline));
            Sleep(250);
        }
    }

    // Free a moment ago, which is as sure as anybody can be.
    [[nodiscard]] static std::uint16_t free_port()
    {
        auto io = kj::setupAsyncIo();
        auto address = io.provider->getNetwork()
                                 .parseAddress("127.0.0.1", 0)
                                 .wait(io.waitScope);
        return static_cast<std::uint16_t>(address->listen()->getPort());
    }

    [[nodiscard]] Phone pair(const std::string& name)
    {
        Phone phone;
        const Json code = desktop->call("pairStart");
        REQUIRE(code.exists());
        const auto url = parse_pairing_url(code.get("url").string());
        REQUIRE(url.has_value());
        CHECK(url->port == gateway_port);
        auto made = connect(*url, kSoon);
        REQUIRE(made.has_value());
        phone.client = std::move(*made);
        const Reply in = phone->pair(*url, name, phone.key);
        INFO(in.code << " " << in.message);
        REQUIRE(in.ok);
        CHECK_FALSE(in.result.get("resumed").boolean(true));
        phone.id = in.result.get("device").string();
        phone.resume = in.result.get("resume").string();
        fingerprint_ = url->fingerprint;
        return phone;
    }

    // Whether the gateway comes to have no connection of this device.
    [[nodiscard]] bool gone(int device) const
    {
        const auto deadline = Clock::now() + kSoon + kSoon;
        while (Clock::now() < deadline) {
            if (!desktop->call("list")
                     .get("items." + std::to_string(device) + ".connected")
                     .boolean(true)) {
                return true;
            }
            Sleep(100);
        }
        return false;
    }

    [[nodiscard]] std::filesystem::path state_dir() const { return dir_.path / "state"; }

    // Whether a connection from this address of the computer's own gets as far
    // as TLS.
    [[nodiscard]] bool lets_in(const std::string& from) const
    {
        ConnectOptions options;
        options.pin = fingerprint_;
        options.from = from;
        return TestClient::connect("127.0.0.1", gateway_port, kSoon, options).has_value();
    }

    [[nodiscard]] Reply come_back(Phone& phone, bool with_token = true,
                                  const std::string& from = {})
    {
        ConnectOptions options;
        options.pin = fingerprint_;
        options.from = from;
        auto made = TestClient::connect("127.0.0.1", gateway_port, kSoon, options);
        REQUIRE(made.has_value());
        phone.client = std::move(*made);
        const Reply in = phone->auth(phone.id, phone.key, with_token ? phone.resume : "");
        if (in.ok) {
            phone.resume = in.result.get("resume").string();
        }
        return in;
    }

    [[nodiscard]] revenant::Expected<std::unique_ptr<rpc::Client>> engine_client(
        rpc::LoginMode mode, const std::string& holder) const
    {
        const auto token = rpc::load_token((dir_.path / "token").string());
        REQUIRE(token.has_value());
        return rpc::Client::connect("127.0.0.1", engine_port,
                                    std::span<const std::uint8_t>(token->data(), token->size()),
                                    mode, holder);
    }

private:
    TempDir dir_;
    std::vector<std::string> options_;
    std::string scene_;
    std::string pipe_ = R"(\\.\pipe\Revenant-gateway-test-)" + unique_name();
    Digest fingerprint_{};
    int engines_ = 0;

public:
    std::uint16_t engine_port = 0;
    std::uint16_t gateway_port = 0;
    std::unique_ptr<Child> engine;
    std::unique_ptr<Child> gateway;
    std::unique_ptr<Desktop> desktop;
};

[[nodiscard]] bool lease(const Phone& phone, std::string_view state, std::size_t from = 0)
{
    return phone->wait_event(
                    "lease", [&](const Json& j) { return j.get("state").string() == state; },
                    kSoon, from)
        .has_value();
}

[[nodiscard]] std::int64_t add_cw(const Phone& phone)
{
    const Reply added = phone->call("addVrx", R"({"hz":100000,"mode":"cw"})");
    INFO(added.code << " " << added.message);
    REQUIRE(added.ok);
    CHECK(added.result.get("hz").integer() == 100'000);
    CHECK(added.result.get("mode").string() == "cw");
    CHECK(added.result.get("openedBy").string() == "client");
    return added.result.get("vrx").integer().value_or(0);
}

// How loud the sound from packet `from` on is, once there is a second of it.
[[nodiscard]] double loudness(const Phone& phone, std::size_t from)
{
    REQUIRE(phone->wait_frames(FrameType::Sound, from + 50, kSoon));
    const auto packets = phone->sound_packets(from);
    const auto pcm = decode_opus(packets);
    REQUIRE(pcm.has_value());
    CHECK(pcm->lost == 0);
    return measure_tone(pcm->channel(0)).rms;
}

// The engine this gateway has started and that still runs, or 0.
[[nodiscard]] DWORD engine_of(const Child& gateway)
{
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    REQUIRE(all != INVALID_HANDLE_VALUE);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    DWORD found = 0;
    for (BOOL more = Process32FirstW(all, &entry); more != 0; more = Process32NextW(all, &entry)) {
        if (entry.th32ParentProcessID == gateway.pid &&
            std::wstring_view(entry.szExeFile) == L"revenant-engine.exe") {
            found = entry.th32ProcessID;
        }
    }
    CloseHandle(all);
    return found;
}

[[nodiscard]] bool engine_gone(const Child& gateway, Millis within)
{
    const auto deadline = Clock::now() + within;
    while (engine_of(gateway) != 0) {
        if (Clock::now() > deadline) {
            return false;
        }
        Sleep(50);
    }
    return true;
}

// As from the Task Manager.
void kill_engine(const Child& gateway)
{
    const DWORD pid = engine_of(gateway);
    REQUIRE(pid != 0);
    const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    REQUIRE(process != nullptr);
    CHECK(TerminateProcess(process, 1) != 0);
    CHECK(WaitForSingleObject(process, 10'000) == WAIT_OBJECT_0);
    CloseHandle(process);
}

// Has the radio on an engine the gateway had to start, with one receiver on the
// scene. The receiver's vrx.
[[nodiscard]] std::int64_t listen_on_own_engine(const Phone& phone)
{
    REQUIRE(phone->wait_event(
                     "lease", [](const Json& j) { return j.get("state").string() == "held"; },
                     Millis(60'000))
                .has_value());
    const Reply opened = phone->call(
        "openSource", R"({"uri":")" + std::string(kScene) + "\"}", Millis(60'000));
    INFO(opened.code << " " << opened.message);
    REQUIRE(opened.ok);
    return add_cw(phone);
}

}  // namespace

TEST_CASE("a client pairs, tunes, sees and hears", "[session]")
{
    Rig rig;
    const Json status = rig.desktop->call("status");
    CHECK(status.get("port").integer() == rig.gateway_port);
    CHECK(status.get("listening.0.address").string() == "127.0.0.1");
    CHECK(status.get("holder").is_null());

    Phone phone = rig.pair("Test phone");
    CHECK(rig.desktop->event("pairing").get("state").string() == "paired");
    CHECK(rig.desktop
              ->event("devices",
                      [](const Json& j) { return j.get("items.0.controlling").boolean(); })
              .exists());

    // The state, in the order the protocol gives it.
    REQUIRE(lease(phone, "held"));
    REQUIRE(phone->wait_event("mix"));
    std::vector<std::string> order;
    for (const Event& e : phone->events()) {
        if (e.name != "hello" && e.name != "sourceStats" && e.name != "detections" && e.name != "ping" &&
            order.size() < 5) {
            order.push_back(e.name);
        }
    }
    // The engine was starting for all this client could know.
    CHECK(order == std::vector<std::string>{"engine", "lease", "engine", "source", "settings"});
    const auto source = phone->wait_event("source");
    REQUIRE(source.has_value());
    CHECK(source->json.get("open").boolean());
    CHECK(source->json.get("backend").string() == "synthetic");

    // Pictures.
    const Reply viewed = phone->call(
        "setView", R"({"view":"main","centerHz":100000,"spanHz":200000,"widthPx":400})");
    REQUIRE(viewed.ok);
    REQUIRE(phone->wait_frames(FrameType::Spectrum, 40, kSoon));
    const auto rows = phone->spectrum_rows();
    CHECK(rows.front().value.sequence == 0);
    std::size_t centred = 0;
    for (const auto& row : rows) {
        REQUIRE(row.value.px.size() == 400);
        CHECK(row.value.trace.size() == 400);
        CHECK(std::ranges::count(row.value.px, std::uint8_t{0}) == 0);
        const auto peak = std::ranges::max_element(row.value.px) - row.value.px.begin();
        centred += std::abs(static_cast<int>(peak) - 200) <= 2 ? 1U : 0U;
    }
    // Keyed, so it is not there in every row. Noise alone would put its peak
    // there once in 80.
    CHECK(centred >= 4);
    const double seconds =
        std::chrono::duration<double>(rows.back().at - rows.front().at).count();
    CHECK(static_cast<double>(rows.size() - 1) / seconds < 75.0);

    const Reply past = phone->call("history", R"({"view":"main","rows":20})");
    REQUIRE(past.ok);
    CHECK(past.result.get("rows").integer() == 20);

    // A receiver, and what it sounds like.
    const std::int64_t vrx = add_cw(phone);
    const std::string which = R"("vrx":)" + std::to_string(vrx);
    REQUIRE(phone->call("audio", "{\"on\":true," + which + "}").ok);
    REQUIRE(phone->wait_frames(FrameType::Sound, 60, kSoon));
    CHECK(phone->sound_packets().front().value.sequence == 0);
    CHECK(loudness(phone, 30) > 0.005);
    CHECK(phone->wait_event("meter").has_value());

    // Muted is silent, and the client's own setting.
    REQUIRE(phone->call("setMix", "{" + which + R"(,"muted":true})").ok);
    CHECK(loudness(phone, phone->frame_count(FrameType::Sound) + 15) < 0.001);
    REQUIRE(phone->call("setMix", "{" + which + R"(,"muted":false})").ok);

    // The passband.
    REQUIRE(phone->call("passband", "{" + which + R"(,"on":true,"raw":true})").ok);
    CHECK(phone->wait_frames(FrameType::Passband, 5, kSoon));
    CHECK(phone->wait_event("passbandInfo").has_value());

    // Tuning answers with where it is. A mode the engine cannot change in place
    // keeps the client's id.
    const Reply tuned = phone->call("tune", "{" + which + R"(,"hz":99000})");
    REQUIRE(tuned.ok);
    CHECK(tuned.result.get("hz").integer() == 99'000);
    const std::size_t mark = phone->event_mark();
    const Reply usb = phone->call("setMode", "{" + which + R"(,"mode":"usb"})");
    REQUIRE(usb.ok);
    CHECK(usb.result.get("vrx").integer() == vrx);
    CHECK(usb.result.get("mode").string() == "usb");
    CHECK(usb.result.get("hz").integer() == 99'000);
    CHECK(loudness(phone, phone->frame_count(FrameType::Sound) + 15) > 0.005);
    CHECK(phone->events("vrxRemoved", mark).empty());

    CHECK(phone->call("engineInfo").result.get("running").boolean());
    CHECK(phone->call("streamStats").result.get("rows.sent").number() > 0);

    // What is not there.
    CHECK(phone->call("setCenter", R"({"hz":1000000})").code == "refused");
    CHECK(phone->call("openSource", R"({"uri":"file:///C:/x.wav"})").code == "refused");
    for (const char* uri :
         {"synthetic:wideband?emitters=1000000000", "synthetic:wideband?emitters=2&bursts=99999",
          "synthetic:wideband?%65mitters=1000000000", "synthetic:wideband?emitters=-1"}) {
        CHECK(phone->call("openSource", R"({"uri":")" + std::string(uri) + "\"}").code ==
              "refused");
    }
    for (int i = 0; i < 64; ++i) {
        REQUIRE(phone->call("labelSource", R"({"label":"x","serial":")" + std::to_string(i) + "\"}")
                    .ok);
    }
    CHECK(phone->call("labelSource", R"({"label":"x","serial":"64"})").code == "refused");
    CHECK(phone->call("labelSource", R"({"label":"y","serial":"63"})").ok);
    CHECK(phone->call("captureStart").code == "unknown_op");
    CHECK(phone->call("removeVrx", R"({"vrx":999})").code == "gone");

    // One tuned and taken away before the engine has said that it was tuned
    // does not come back as another.
    const std::size_t before = phone->event_mark();
    const std::string brief = std::to_string(add_cw(phone));
    phone->send_command("tune", R"({"hz":100020,"vrx":)" + brief + "}");
    phone->send_command("setMode", R"({"mode":"usb","vrx":)" + brief + "}");
    phone->send_command("removeVrx", R"({"vrx":)" + brief + "}");
    REQUIRE(phone->wait_event("vrxRemoved", {}, kSoon, before));
    Sleep(500);
    for (const Event& e : phone->events("vrx", before)) {
        const auto id_seen = e.json.get("vrx").integer();
        CHECK((id_seen == vrx || std::to_string(id_seen.value_or(0)) == brief));
    }
    CHECK(phone->events("vrxRemoved", before).size() == 1);

    // Gone, after the reply that says so.
    const std::uint64_t id = phone->send_command("removeVrx", "{" + which + "}");
    REQUIRE(phone->wait_reply(id).value_or(Reply{}).ok);
    const auto removed = phone->wait_event(
        "vrxRemoved", [&](const Json& j) { return j.get("vrx").integer() == vrx; });
    REQUIRE(removed.has_value());
    CHECK(removed->json.get("cause").string() == "client");

    // Another source, which has nothing of the last one.
    const Reply opened = phone->call(
        "openSource",
        R"({"uri":"synthetic:wideband?rate=2400000&emitters=2&seed=5"})", Millis(60'000));
    INFO(opened.code << " " << opened.message);
    REQUIRE(opened.ok);
    CHECK(opened.result.get("rateHz").integer() == 2'400'000);
    REQUIRE(phone->call("closeSource", "{}", Millis(60'000)).ok);
    CHECK(phone->wait_event("source", [](const Json& j) { return !j.get("open").boolean(true); })
              .has_value());
    CHECK(phone->call("addVrx", R"({"hz":1,"mode":"am"})").code == "no_source");

    CHECK(phone->faults().empty());
}

namespace {

// A stereo station, 1000 Hz left and 1700 Hz right, and a mono one with 1000 Hz,
// at fixed frequencies in a span that can be moved.
constexpr std::string_view kStations =
    "synthetic:wideband?rate=1200000&center=98000000&stations=wfm@98200000,am@97700000"
    "&retune_loss_ms=330";

[[nodiscard]] Pcm hear(const Phone& phone, std::size_t from, std::size_t packets = 75)
{
    REQUIRE(phone->wait_frames(FrameType::Sound, from + packets, kSoon));
    const auto pcm = decode_opus(phone->sound_packets(from));
    REQUIRE(pcm.has_value());
    CHECK(pcm->lost == 0);
    return *pcm;
}

}  // namespace

TEST_CASE("a client that asks for stereo hears a station's left and right", "[session][stereo]")
{
    Rig rig({}, false, kStations);
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const Reply added = phone->call("addVrx", R"({"hz":98200000,"mode":"wfm"})");
    INFO(added.code << " " << added.message);
    REQUIRE(added.ok);
    const std::string which =
        R"("vrx":)" + std::to_string(added.result.get("vrx").integer().value_or(0));
    const Reply on = phone->call("audio", "{\"on\":true,\"stereo\":true," + which + "}");
    REQUIRE(on.ok);
    CHECK(on.result.get("stereo").boolean());

    const auto apart = [&](std::size_t from) {
        const Pcm pcm = hear(phone, from);
        REQUIRE(pcm.channels == 2);
        const auto left = pcm.channel(0);
        const auto right = pcm.channel(1);
        INFO("left " << amplitude_at(left, 1000.0) << " and " << amplitude_at(left, 1700.0)
                     << ", right " << amplitude_at(right, 1000.0) << " and "
                     << amplitude_at(right, 1700.0));
        CHECK(amplitude_at(left, 1000.0) > 0.05);
        CHECK(amplitude_at(right, 1700.0) > 0.05);
        CHECK(amplitude_at(left, 1700.0) < 0.1 * amplitude_at(right, 1700.0));
        CHECK(amplitude_at(right, 1000.0) < 0.1 * amplitude_at(left, 1000.0));
    };
    apart(50);

    // The radio's centre is moved and the station with it in the span, as on a
    // radio that can do it.
    CHECK(phone->wait_event("source")->json.get("canRetune").boolean());
    const Reply moved = phone->call("setCenter", R"({"hz":98300000})");
    INFO(moved.code << " " << moved.message);
    REQUIRE(moved.ok);
    apart(phone->frame_count(FrameType::Sound) + 75);
    CHECK(phone->events("vrxRemoved").empty());

    // A receiver outside the new span is gone.
    REQUIRE(phone->call("setCenter", R"({"hz":105000000})").ok);
    CHECK(phone->wait_event("vrxRemoved", {}, kSoon).has_value());
    CHECK(phone->faults().empty());
}

TEST_CASE("stereo and spatial change over while a client listens", "[session][stereo]")
{
    Rig rig({}, false, kStations);
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const Reply added = phone->call("addVrx", R"({"hz":97700000,"mode":"am"})");
    INFO(added.code << " " << added.message);
    REQUIRE(added.ok);
    const std::string which =
        R"("vrx":)" + std::to_string(added.result.get("vrx").integer().value_or(0));

    // As a client that has never heard of stereo asks.
    const Reply on = phone->call("audio", "{\"on\":true," + which + "}");
    REQUIRE(on.ok);
    CHECK_FALSE(on.result.get("stereo").boolean(true));
    CHECK(hear(phone, 50).channels == 1);

    REQUIRE(phone->call("audio", R"({"on":true,"stereo":true})").ok);
    REQUIRE(phone->wait_event("mix"));
    const std::size_t mark = phone->event_mark();
    REQUIRE(phone->wait_frames(FrameType::Sound, phone->frame_count(FrameType::Sound) + 100,
                               kSoon));
    REQUIRE(phone->call("setMix", "{\"spatial\":true," + which + "}").ok);
    const auto placed = phone->wait_event("mix", {}, kSoon, mark);
    REQUIRE(placed.has_value());
    CHECK(placed->json.get("items.0.spatial").boolean());

    // Low in the span, so to the left.
    const Pcm pcm = hear(phone, phone->frame_count(FrameType::Sound) + 25);
    REQUIRE(pcm.channels == 2);
    CHECK(amplitude_at(pcm.channel(0), 1000.0) > 1.1 * amplitude_at(pcm.channel(1), 1000.0));
    REQUIRE(phone->call("audio", R"({"on":true,"stereo":false})").ok);
    REQUIRE(phone->wait_frames(FrameType::Sound, phone->frame_count(FrameType::Sound) + 50,
                               kSoon));

    // Three streams, each whole and from 0, with no more than a packet between.
    const auto packets = phone->sound_packets();
    std::vector<int> streams;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const SoundPacket& now = packets[i].value;
        if (i == 0 || now.channels != packets[i - 1].value.channels) {
            CHECK(now.sequence == 0);
            streams.push_back(now.channels);
        } else {
            CHECK(now.sequence == packets[i - 1].value.sequence + 1);
        }
        if (i >= 50) {
            CHECK(now.time_ns - packets[i - 1].value.time_ns < 60'000'000);
        }
    }
    CHECK(streams == std::vector<int>{1, 2, 1});
    CHECK(phone->faults().empty());
}

TEST_CASE("each client has the form it asked for", "[session][stereo]")
{
    Rig rig({}, false, kStations);
    const Phone one = rig.pair("First");
    REQUIRE(lease(one, "held"));
    const Reply added = one->call("addVrx", R"({"hz":98200000,"mode":"wfm"})");
    REQUIRE(added.ok);
    REQUIRE(one->call("audio", R"({"on":true,"stereo":true})").ok);
    CHECK(hear(one, 25, 25).channels == 2);

    // The next one takes over the receiver and not the stereo.
    const Phone two = rig.pair("Second");
    REQUIRE(two->wait_event("lease"));
    REQUIRE(two->call("takeOver", "{}", kSoon).ok);
    const Reply on = two->call("audio", R"({"on":true})");
    REQUIRE(on.ok);
    CHECK_FALSE(on.result.get("stereo").boolean(true));
    const Pcm pcm = hear(two, 50);
    CHECK(pcm.channels == 1);
    CHECK(amplitude_at(pcm.channel(0), 1000.0) > 0.02);
    CHECK(amplitude_at(pcm.channel(0), 1700.0) > 0.02);

    // And the first finds its own again.
    REQUIRE(one->call("takeOver", "{}", kSoon).ok);
    CHECK(hear(one, one->frame_count(FrameType::Sound) + 25, 25).channels == 2);
    CHECK(one->faults().empty());
    CHECK(two->faults().empty());
}

// The recordings published for clients. Short, because they are read by people.
TEST_CASE("sessions to publish", "[.record-sessions]")
{
    Rig rig;
    const auto record = [](const Phone& phone, const std::string& name) {
        if (const auto path = recording(name)) {
            std::filesystem::create_directories(path->parent_path());
            REQUIRE(phone->record(*path).has_value());
        }
    };
    Phone phone = rig.pair("Test phone");
    record(phone, "pair-and-listen");
    REQUIRE(lease(phone, "held"));
    REQUIRE(phone->wait_event("mix"));
    const std::string which = R"("vrx":)" + std::to_string(add_cw(phone));
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":100000,"spanHz":200000,"widthPx":400})")
                .ok);
    REQUIRE(phone->call("audio", "{\"on\":true," + which + "}").ok);
    REQUIRE(phone->wait_frames(FrameType::Sound, 20, kSoon));
    REQUIRE(phone->call("tune", "{" + which + R"(,"hz":100010})").ok);
    phone->drop();

    REQUIRE(rig.come_back(phone).ok);
    record(phone, "resume");
    REQUIRE(lease(phone, "held"));
    REQUIRE(phone->wait_frames(FrameType::Sound, 10, kSoon));

    const Phone other = rig.pair("Test tablet");
    record(other, "take-over");
    REQUIRE(lease(other, "inUse"));
    REQUIRE(other->call("takeOver", "{}", kSoon).ok);
    REQUIRE(other->call("removeVrx", "{" + which + "}").ok);
    REQUIRE(other->wait_event("vrxRemoved"));
    REQUIRE(other->call("release").ok);
    REQUIRE(lease(other, "lost"));
}

TEST_CASE("a dropped client comes back to what it had", "[session]")
{
    Rig rig;
    Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const std::int64_t vrx = add_cw(phone);
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":100000,"spanHz":200000,"widthPx":200})")
                .ok);
    phone->drop();

    Reply in = rig.come_back(phone);
    REQUIRE(in.ok);
    CHECK(in.result.get("resumed").boolean());
    REQUIRE(lease(phone, "held"));
    const auto kept = phone->wait_event("vrx");
    REQUIRE(kept.has_value());
    CHECK(kept->json.get("vrx").integer() == vrx);
    CHECK(phone->wait_frames(FrameType::Spectrum, 5, kSoon));

    // Without the token the receivers are still there and the views are not.
    phone->drop();
    in = rig.come_back(phone, false);
    REQUIRE(in.ok);
    CHECK_FALSE(in.result.get("resumed").boolean(true));
    CHECK(phone->wait_event("vrx").has_value());
    Sleep(500);
    CHECK(phone->frame_count(FrameType::Spectrum) == 0);

    // A second connection of the same client ends the first.
    const std::unique_ptr<TestClient> first = std::move(phone.client);
    REQUIRE(rig.come_back(phone).ok);
    CHECK(first->wait_closed(kSoon));
    CHECK(first->bye_reason() == "replaced");
}

// Every group of commands once, through a gateway and an engine that are both
// real. What each does in detail is tested with its part.
TEST_CASE("the features answer on a real engine", "[session]")
{
    Rig rig;
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const std::int64_t vrx = add_cw(phone);
    const std::string which = R"("vrx":)" + std::to_string(vrx);
    const auto ok = [&](const std::string& op, const std::string& args = "{}") {
        const Reply reply = phone->call(op, args, Millis(60'000));
        INFO(op << " " << args << ": " << reply.code << " " << reply.message);
        CHECK(reply.ok);
        return reply.result;
    };
    const auto refused = [&](const std::string& op, const std::string& args, std::string_view code) {
        const Reply reply = phone->call(op, args, Millis(60'000));
        INFO(op << " " << args << ": " << reply.code << " " << reply.message);
        CHECK_FALSE(reply.ok);
        CHECK(reply.code == code);
    };

    for (const char* event : {"calibration", "transcriptionStatus", "bursts", "dv", "calls",
                              "talkgroups", "timeShift", "memories"}) {
        INFO(event);
        CHECK(phone->wait_event(event, {}, kSoon).has_value());
    }

    // Noise, detection, calibration.
    CHECK(ok("getCalibration").get("open").boolean());
    ok("setCalibration", R"({"correctionPpb":100})");
    ok("setRadioNoise", R"({"comb":true})");
    ok("setDetection", R"({"minConfidence":0.5})");
    CHECK(ok("setNoise", "{" + which + R"(,"blanker":true,"blankerDb":15})").get("vrx").integer() ==
          vrx);
    CHECK(ok("engineInfo").get("startable").boolean());
    CHECK_FALSE(ok("engineInfo").get("startedByGateway").boolean(true));
    {
        // The engine's own refusal, in the gateway's words.
        const std::int64_t fm =
            ok("addVrx", R"({"hz":100000,"mode":"nfm"})").get("vrx").integer().value_or(0);
        const std::string of_fm = "{\"vrx\":" + std::to_string(fm);
        const Reply notch = phone->call(
            "setNoise",
            of_fm + R"(,"notches":[{"offsetHz":0,"widthHz":50,"depthDb":30,"on":true}]})");
        CHECK(notch.code == "refused");
        CHECK(notch.message ==
              "A notch cannot be set at 0 Hz from the carrier: nothing there can be heard in NFM.");
        ok("removeVrx", of_fm + "}");
    }

    // Tuning and decoders.
    CHECK(ok("setAft", "{" + which + R"(,"on":true})").get("aft").boolean());
    ok("setAft", "{" + which + R"(,"on":false})");
    ok("setAutoFilter", "{" + which + R"(,"on":true})");
    CHECK(ok("listDecoders").get("decoders.0.name").exists());
    CHECK(ok("setMode", "{" + which + R"(,"mode":"nfm"})").get("mode").string() == "nfm");
    ok("setDecoders", "{" + which + R"(,"names":["pocsag"]})");
    ok("setDecoders", "{" + which + R"(,"names":[]})");
    refused("setRdsRegion", "{" + which + R"(,"region":"rds"})", "refused");
    CHECK(ok("setMode", "{" + which + R"(,"mode":"wfm"})").get("mode").string() == "wfm");
    ok("setRdsRegion", "{" + which + R"(,"region":"rds"})");
    CHECK(phone->wait_event("rds", [&](const Json& j) { return j.get("vrx").integer() == vrx; },
                            kSoon)
              .has_value());

    // Speech is left off: on, it would fetch a model.
    ok("setTranscription", R"({"on":false})");
    ok("setVrxTranscribe", "{" + which + R"(,"choice":"off"})");

    // Pictures and bursts.
    CHECK_FALSE(ok("listImages").get("items.0").exists());
    refused("getImage", R"({"image":1})", "gone");
    ok("clearImages");
    ok("clearBursts");

    // Voice and calls.
    CHECK(ok("autoDv", R"({"on":true})").get("on").boolean());
    ok("autoDv", R"({"on":false})");
    ok("setTrunkRules", R"({"allow":"100, 200"})");
    ok("setTrunkAliases", R"({"items":[{"system":"","talkgroup":200,"alias":"Public works"}]})");
    ok("clearCalls");

    // The library. This gateway has no desktop, so no folder is allowed.
    ok("listRecordings");
    ok("captureSettings");
    ok("listVocoders");
    ok("listPlugins");

    // Memories, in this test's own file.
    const Json list = ok("listMemories");
    CHECK(list.get("writable").boolean());
    const Json saved =
        ok("saveMemory", R"({"item":{"name":"Beacon","hz":100000,"mode":"cw"},"revision":")" +
                             list.get("revision").string() + "\"}");
    CHECK(saved.get("item.name").string() == "Beacon");
    refused("saveMemory",
            R"({"item":{"name":"Late","hz":100001,"mode":"cw"},"revision":")" +
                list.get("revision").string() + "\"}",
            "refused");
    CHECK(ok("exportMemories", R"({"format":"json"})").get("data").exists());

    // Time shift: the rows of the past are marked as such.
    ok("setTimeShift", R"({"seconds":30,"budgetBytes":"2147483648"})");
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":100000,"spanHz":200000,"widthPx":200})")
                .ok);
    const auto filled = phone->wait_event(
        "timeShift",
        [](const Json& j) {
            const std::string from = j.get("oldestNs").string();
            const std::string to = j.get("newestNs").string();
            return !from.empty() && !to.empty() && std::stoll(to) - std::stoll(from) > 3'000'000'000;
        },
        Millis(30'000));
    REQUIRE(filled.has_value());
    const std::string at =
        std::to_string(std::stoll(filled->json.get("newestNs").string()) - 2'500'000'000);
    ok("startReplay", R"({"atNs":")" + at + R"("})");
    ok("stopReplay");

    CHECK(phone->faults().empty());
}

TEST_CASE("one client at a time has the radio", "[session]")
{
    Rig rig;
    const Phone one = rig.pair("First");
    REQUIRE(lease(one, "held"));
    const std::int64_t vrx = add_cw(one);

    const Phone two = rig.pair("Second");
    const auto refused = two->wait_event("lease");
    REQUIRE(refused.has_value());
    CHECK(refused->json.get("state").string() == "inUse");
    CHECK(refused->json.get("holder").string() == "First");
    CHECK(two->call("addVrx", R"({"hz":100000})").code == "no_lease");

    // The receivers pass to the one that takes it.
    const Reply taken = two->call("takeOver", "{}", kSoon);
    INFO(taken.code << " " << taken.message);
    REQUIRE(taken.ok);
    REQUIRE(lease(one, "lost"));
    CHECK(one->events("lease").back().json.get("holder").string() == "Second");
    const auto passed = two->wait_event("vrx");
    REQUIRE(passed.has_value());
    CHECK(passed->json.get("vrx").integer() == vrx);
    CHECK(two->call("tune", R"({"hz":100010,"vrx":)" + std::to_string(vrx) + "}").ok);
    CHECK(one->call("tune", R"({"hz":100010,"vrx":)" + std::to_string(vrx) + "}").code ==
          "no_lease");

    // Given up, it is anybody's, and nobody gets it without asking.
    std::size_t mark = one->event_mark();
    REQUIRE(two->call("release").ok);
    const auto free = one->wait_event("lease", {}, kSoon, mark);
    REQUIRE(free.has_value());
    CHECK(free->json.get("state").string() == "inUse");
    CHECK_FALSE(free->json.get("holder").is_string());
    REQUIRE(one->call("takeOver", "{}", kSoon).ok);

    // A program that is not one of ours, as the desktop is.
    mark = one->event_mark();
    const auto desktop = rig.engine_client(rpc::LoginMode::TakeOver, "Desktop");
    REQUIRE(desktop.has_value());
    const auto lost = one->wait_event("lease", {}, kSoon, mark);
    REQUIRE(lost.has_value());
    CHECK(lost->json.get("state").string() == "lost");
    CHECK(lost->json.get("holder").string() == "Desktop");
    REQUIRE(two->call("takeOver", "{}", kSoon).ok);
    CHECK(lease(two, "held"));
}

TEST_CASE("a client that stays away gives the radio up", "[session]")
{
    Rig rig({"--linger-ms", "300"});
    Phone one = rig.pair("First");
    REQUIRE(lease(one, "held"));
    static_cast<void>(add_cw(one));
    one->drop();
    Sleep(1500);
    const Phone two = rig.pair("Second");
    REQUIRE(lease(two, "held"));
    REQUIRE(two->wait_event("mix"));
    CHECK(two->events("vrx").empty());
}

// What the system does to a client in the background: it reads no more, and its
// connection stays.
TEST_CASE("a suspended client is closed as stalled and comes back at once", "[session]")
{
    Rig rig({"--stalled-ms", "1500"});
    Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const std::int64_t vrx = add_cw(phone);

    // Often enough that anything counted as a failed attempt would show.
    for (int round = 0; round < 8; ++round) {
        INFO("round " << round);
        REQUIRE(phone->call(
                         "setView",
                         R"({"view":"main","centerHz":100000,"spanHz":200000,"widthPx":4000})")
                    .ok);
        phone->pause(true);
        // The sockets take what they hold first, and then nothing moves.
        REQUIRE(rig.gone(0));
        phone->pause(false);
        REQUIRE(phone->wait_closed(kSoon));
        CHECK(phone->bye_reason() == "stalled");

        const Reply in = rig.come_back(phone);
        INFO(in.code << " " << in.message);
        REQUIRE(in.ok);
        CHECK(in.result.get("resumed").boolean());
        REQUIRE(lease(phone, "held"));
        const auto kept = phone->wait_event("vrx");
        REQUIRE(kept.has_value());
        CHECK(kept->json.get("vrx").integer() == vrx);
    }
}

TEST_CASE("a suspended client that stays away gives the radio up", "[session]")
{
    Rig rig({"--stalled-ms", "1500", "--linger-ms", "500"});
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":100000,"spanHz":200000,"widthPx":4000})")
                .ok);
    phone->pause(true);
    REQUIRE(rig.gone(0));
    // Free for the next one, without taking it over.
    Sleep(1500);
    const Phone other = rig.pair("Test tablet");
    CHECK(lease(other, "held"));
}

TEST_CASE("a revoked client is put out and stays out", "[session]")
{
    Rig rig;
    Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const std::string device = R"(,"device":")" + phone.id + "\"";
    CHECK(rig.desktop->call("rename", device + R"(,"name":"Kitchen")").get("name").string() ==
          "Kitchen");
    CHECK(rig.desktop->call("list").get("items.0.name").string() == "Kitchen");
    REQUIRE(rig.desktop->call("revoke", device).exists());
    CHECK(phone->wait_closed(kSoon));
    CHECK(phone->bye_reason() == "revoked");
    CHECK(rig.desktop->call("list").get("items").size() == 0);
    CHECK(rig.desktop->call("status").get("holder").is_null());
    const Reply again = rig.come_back(phone);
    CHECK_FALSE(again.ok);
    CHECK(again.code == "revoked");
}

TEST_CASE("the receivers come back with an engine that was restarted", "[session]")
{
    Rig rig;
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const std::int64_t vrx = add_cw(phone);
    const std::size_t mark = phone->event_mark();
    rig.engine.reset();
    REQUIRE(phone->wait_event(
                     "engine", [](const Json& j) { return j.get("state").string() == "down"; },
                     kSoon, mark)
                .has_value());
    CHECK(phone->call("addVrx", R"({"hz":100000})").code != "");
    rig.start_engine();
    const auto back = phone->wait_event("vrx", {}, Millis(20'000), mark);
    REQUIRE(back.has_value());
    CHECK(back->json.get("vrx").integer() == vrx);
    CHECK(phone->events("vrxRemoved", mark).empty());
    CHECK(phone->call("tune", R"({"hz":100010,"vrx":)" + std::to_string(vrx) + "}").ok);
    // It was not started from here.
    CHECK(phone->call("restartEngine").code == "refused");
}

TEST_CASE("an engine the gateway started is restarted for the client", "[session]")
{
    Rig rig({}, true);
    const Phone phone = rig.pair("Test phone");
    REQUIRE(phone->wait_event(
                     "lease", [](const Json& j) { return j.get("state").string() == "held"; },
                     Millis(60'000))
                .has_value());
    const auto source = phone->wait_event("source");
    REQUIRE(source.has_value());
    CHECK_FALSE(source->json.get("open").boolean(true));
    const Reply opened = phone->call(
        "openSource", R"({"uri":")" + std::string(kScene) + "\"}", Millis(60'000));
    INFO(opened.code << " " << opened.message);
    REQUIRE(opened.ok);
    const std::int64_t vrx = add_cw(phone);
    const Reply info = phone->call("engineInfo");
    REQUIRE(info.ok);
    CHECK(info.result.get("startedByGateway").boolean());
    CHECK(info.result.get("startable").boolean());

    // Another audio rate waits for the next engine.
    const Reply high =
        phone->call("setSetting", R"({"name":"highRateAudio","value":true})", Millis(60'000));
    REQUIRE(high.ok);
    CHECK(high.result.get("needsRestart").boolean());

    const std::size_t mark = phone->event_mark();
    const Reply restarted = phone->call("restartEngine", "{}", Millis(60'000));
    INFO(restarted.code << " " << restarted.message);
    REQUIRE(restarted.ok);
    const auto back = phone->wait_event("vrx", {}, kSoon, mark);
    REQUIRE(back.has_value());
    CHECK(back->json.get("vrx").integer() == vrx);
    CHECK(phone->events("vrxRemoved", mark).empty());
    CHECK(phone->call("tune", R"({"hz":100010,"vrx":)" + std::to_string(vrx) + "}").ok);
    CHECK_FALSE(phone->call("setSetting", R"({"name":"highRateAudio","value":true})")
                    .result.get("needsRestart")
                    .boolean(true));
    const Reply wide = phone->call("setMode", R"({"mode":"nfm","vrx":)" + std::to_string(vrx) + "}");
    REQUIRE(wide.ok);
    CHECK(wide.result.get("audioRateHz").integer() == 96'000);
    // What the client hears stays as it was.
    REQUIRE(phone->call("audio", R"({"on":true,"vrx":)" + std::to_string(vrx) + "}").ok);
    CHECK(phone->wait_frames(FrameType::Sound, 20, kSoon));
}

TEST_CASE("an engine killed while its client is away stays down until it is back", "[session]")
{
    Rig rig({}, true);
    Phone phone = rig.pair("Test phone");
    const std::int64_t vrx = listen_on_own_engine(phone);

    phone->close();
    REQUIRE(rig.gone(0));
    kill_engine(*rig.gateway);
    // Longer than the 5 s a link leaves between two starts, and well inside the
    // time the client keeps the radio.
    const auto until = Clock::now() + 9s;
    bool came_back = false;
    while (!came_back && Clock::now() < until) {
        came_back = engine_of(*rig.gateway) != 0;
        Sleep(50);
    }
    CHECK_FALSE(came_back);

    const Reply in = rig.come_back(phone);
    REQUIRE(in.ok);
    CHECK(in.result.get("resumed").boolean());
    const auto back = phone->wait_event("vrx", {}, Millis(60'000));
    REQUIRE(back.has_value());
    CHECK(back->json.get("vrx").integer() == vrx);
    CHECK(engine_of(*rig.gateway) != 0);
}

TEST_CASE("an engine that dies under a connected client is started again", "[session]")
{
    Rig rig({}, true);
    const Phone phone = rig.pair("Test phone");
    const std::int64_t vrx = listen_on_own_engine(phone);
    const std::size_t mark = phone->event_mark();
    kill_engine(*rig.gateway);
    const auto back = phone->wait_event("vrx", {}, Millis(60'000), mark);
    REQUIRE(back.has_value());
    CHECK(back->json.get("vrx").integer() == vrx);
    CHECK(engine_of(*rig.gateway) != 0);
}

TEST_CASE("exit ends the engine the gateway started and not the gateway", "[session]")
{
    Rig rig({}, true);
    Phone phone = rig.pair("Test phone");
    static_cast<void>(listen_on_own_engine(phone));
    const DWORD first = engine_of(*rig.gateway);
    REQUIRE(first != 0);

    // One that does not have the radio ends nothing.
    const Phone other = rig.pair("Test tablet");
    REQUIRE(lease(other, "inUse"));
    CHECK(other->call("exit").code == "no_lease");
    CHECK(engine_of(*rig.gateway) == first);

    const std::size_t mark = phone->event_mark();
    const Reply done = phone->call("exit", "{}", Millis(20'000));
    INFO(done.code << " " << done.message);
    REQUIRE(done.ok);
    CHECK(done.result.get("engine").string() == "stopped");
    CHECK_FALSE(done.result.has("reason"));
    // It is gone by the time the reply says so.
    CHECK(engine_of(*rig.gateway) == 0);
    const auto lost = phone->wait_event("lease", {}, kSoon, mark);
    REQUIRE(lost.has_value());
    CHECK(lost->json.get("state").string() == "lost");
    CHECK_FALSE(lost->json.get("holder").is_string());
    CHECK(phone->wait_event(
                   "engine", [](const Json& j) { return j.get("state").string() == "down"; },
                   kSoon, mark)
              .has_value());
    CHECK(phone->call("exit").code == "no_lease");
    phone->close();

    // Nobody asks, so it stays down, and the gateway is there for the next one.
    Sleep(3000);
    CHECK(engine_of(*rig.gateway) == 0);
    CHECK_FALSE(rig.gateway->ended(Millis(0)));
    const Reply in = rig.come_back(phone);
    REQUIRE(in.ok);
    CHECK_FALSE(in.result.get("resumed").boolean(true));
    REQUIRE(phone->wait_event(
                     "lease", [](const Json& j) { return j.get("state").string() == "held"; },
                     Millis(60'000))
                .has_value());
    CHECK(engine_of(*rig.gateway) != 0);

    // An app on its way out does not wait for the reply.
    phone->send_command("exit");
    phone->close();
    CHECK(engine_gone(*rig.gateway, Millis(8'000)));
}

TEST_CASE("exit leaves an engine that somebody else started", "[session]")
{
    Rig rig;
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const Reply done = phone->call("exit", "{}", Millis(20'000));
    INFO(done.code << " " << done.message);
    REQUIRE(done.ok);
    CHECK(done.result.get("engine").string() == "leftRunning");
    CHECK(done.result.get("reason").string() == "notStartedHere");
    CHECK_FALSE(rig.engine->ended(Millis(1000)));
    // Given up all the same.
    CHECK(rig.engine_client(rpc::LoginMode::Claim, "Desktop").has_value());
}

TEST_CASE("a client whose app was ended does not keep the engine", "[session]")
{
    // The other waits are the ordinary ones, 30 s and more.
    Rig rig({"--ended-linger-ms", "500"}, true);
    Phone phone = rig.pair("Test phone");
    static_cast<void>(listen_on_own_engine(phone));
    const DWORD first = engine_of(*rig.gateway);

    // A goodbye is from an app that still runs.
    phone->close();
    Sleep(4000);
    CHECK(engine_of(*rig.gateway) == first);
    Reply in = rig.come_back(phone);
    REQUIRE(in.ok);
    CHECK(in.result.get("resumed").boolean());

    // In the background a cut may be the phone's doing, and the app comes back.
    REQUIRE(phone->call("foreground", R"({"on":false})").ok);
    phone->drop();
    Sleep(4000);
    CHECK(engine_of(*rig.gateway) == first);
    in = rig.come_back(phone);
    REQUIRE(in.ok);
    CHECK(in.result.get("resumed").boolean());

    phone->drop();
    CHECK(engine_gone(*rig.gateway, Millis(8'000)));
}

TEST_CASE("the engine ends with the time its client had to come back", "[session]")
{
    Rig rig({"--linger-ms", "300"}, true);
    const Phone phone = rig.pair("Test phone");
    static_cast<void>(listen_on_own_engine(phone));
    phone->close();
    // Short of the 10 s the link itself would wait.
    CHECK(engine_gone(*rig.gateway, Millis(8'000)));
}

TEST_CASE("the top of the widest view is not empty", "[session]")
{
    // One station 8 kHz below the top of the band, which the engine's bins have
    // below its bottom.
    constexpr double kTopHz = 1'192'000;
    Rig rig({}, false,
            "synthetic:wideband?rate=2400032&emitters=1&modes=am&span_low=1187000"
            "&span_high=1197000&seed=4");
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":0,"spanHz":2400032,"widthPx":1000})")
                .ok);
    REQUIRE(phone->wait_frames(FrameType::Spectrum, 60, kSoon));
    std::size_t there = 0;
    for (const auto& row : phone->spectrum_rows()) {
        CHECK(std::ranges::count(row.value.px, std::uint8_t{0}) == 0);
        const auto peak = std::ranges::max_element(row.value.px) - row.value.px.begin();
        const double hz = row.value.left_hz + (static_cast<double>(peak) + 0.5) *
                                                  row.value.span_hz / 1000.0;
        there += std::abs(hz - kTopHz) <= 5'000.0 ? 1U : 0U;
    }
    CHECK(there >= 40);

    const auto found = phone->wait_event(
        "detections",
        [&](const Json& j) {
            const auto hz = j.get("items.0.centerHz").integer();
            return hz && std::abs(static_cast<double>(*hz) - kTopHz) <= 5'000.0;
        },
        Millis(30'000));
    const auto told = phone->events("detections");
    INFO((told.empty() ? "no detections" : told.back().json.text()));
    CHECK(found.has_value());
}

TEST_CASE("a recording that states nothing plays with a client's values", "[session]")
{
    const TempDir tapes;
    // Six seconds of a tone 120 kHz above the centre, as cs16 at 960 kS/s.
    {
        constexpr std::int16_t kTone[8][2] = {{8000, 0},  {5657, 5657},   {0, 8000},  {-5657, 5657},
                                              {-8000, 0}, {-5657, -5657}, {0, -8000}, {5657, -5657}};
        std::string turns;
        for (int i = 0; i < 1000; ++i) {
            turns.append(reinterpret_cast<const char*>(kTone), sizeof kTone);
        }
        std::ofstream raw(tapes.path / "bare.raw", std::ios::binary);
        for (int i = 0; i < 6 * 120; ++i) {
            raw << turns;
        }
        // One that states all but its centre.
        std::ofstream(tapes.path / "part.sigmf-data", std::ios::binary)
            << std::string(96'000, 'x');
        std::ofstream(tapes.path / "part.sigmf-meta", std::ios::binary)
            << R"({"global":{"core:datatype":"cu8","core:sample_rate":48000,)"
            << R"("core:version":"1.0.0"},"captures":[{"core:sample_start":0}],"annotations":[]})";
    }
    Rig rig({"--recording", (tapes.path / "bare.raw").string()});
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));

    // "recent" is what the desktop opened, "items" what its folder holds, and
    // a folder lists no .raw.
    const auto listed = [&](const std::string& name, const char* list = "items") {
        const Reply reply = phone->call("listRecordings");
        REQUIRE(reply.ok);
        for (const Json& item : reply.result.get(list).items()) {
            if (item.get("name").string() == name) {
                return item;
            }
        }
        return Json();
    };
    const auto needs = [](const Json& item) {
        std::vector<std::string> out;
        for (const Json& one : item.get("needs").items()) {
            out.push_back(one.string());
        }
        return out;
    };
    using Names = std::vector<std::string>;
    const Json bare = listed("bare.raw", "recent");
    CHECK(needs(bare) == Names{"centerHz", "sampleRate", "format"});
    CHECK_FALSE(bare.has("uri"));
    CHECK(needs(listed("part.sigmf-meta")) == Names{"centerHz"});

    const auto open = [&](const std::string& file, const std::string& values) {
        return phone->call("openSource", R"({"uri":")" + file + "\"" + values + "}",
                           Millis(60'000));
    };
    const std::string file = bare.get("file").string();
    CHECK(open(file, "").code == "refused");
    const Reply missing = open(file, R"(,"centerHz":7100000,"sampleRate":960000)");
    CHECK(missing.code == "refused");
    CHECK(missing.message.contains("format"));
    const Reply other = open(listed("part.sigmf-meta").get("file").string(),
                             R"(,"centerHz":7100000,"sampleRate":960000)");
    CHECK(other.code == "refused");
    CHECK(other.message.contains("states 48000 S/s"));

    const Reply opened =
        open(file, R"(,"centerHz":7100000,"sampleRate":960000,"format":"cs16")");
    INFO(opened.code << " " << opened.message);
    REQUIRE(opened.ok);
    CHECK(opened.result.get("rateHz").integer() == 960'000);
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":7220000,"spanHz":200000,"widthPx":400})")
                .ok);
    REQUIRE(phone->wait_frames(FrameType::Spectrum, 20, kSoon));
    const auto rows = phone->spectrum_rows();
    const auto& row = rows.back().value;
    REQUIRE(row.px.size() == 400);
    const auto peak = std::ranges::max_element(row.px) - row.px.begin();
    CHECK(std::abs(static_cast<int>(peak) - 200) <= 2);

    // Nothing is kept, and there is still no desktop to change.
    CHECK(needs(listed("bare.raw", "recent")).size() == 3);
    CHECK(phone->call("captureSettings", R"({"on":true})").code == "refused");
    CHECK(phone->faults().empty());
}

// A source opened over another one ends every subscription in the engine, which
// has no way to say so for the spectrum. Each step goes from the one before it,
// and none closes the source first, because that hides the fault.
TEST_CASE("a source opened over another one is seen and heard", "[session]")
{
    const TempDir tapes;
    // Twelve seconds of a tone an eighth of the rate above the centre.
    const auto tape = [&](const std::string& name, std::int64_t rate, std::int64_t center) {
        constexpr std::int16_t kTone[8][2] = {{8000, 0},  {5657, 5657},   {0, 8000},  {-5657, 5657},
                                              {-8000, 0}, {-5657, -5657}, {0, -8000}, {5657, -5657}};
        std::string turns;
        for (int i = 0; i < 1000; ++i) {
            turns.append(reinterpret_cast<const char*>(kTone), sizeof kTone);
        }
        std::ofstream data(tapes.path / (name + ".sigmf-data"), std::ios::binary);
        for (std::int64_t i = 0; i < 12 * rate / 8000; ++i) {
            data << turns;
        }
        std::ofstream(tapes.path / (name + ".sigmf-meta"), std::ios::binary)
            << R"({"global":{"core:datatype":"ci16_le","core:sample_rate":)" << rate
            << R"(,"core:version":"1.0.0"},"captures":[{"core:sample_start":0,"core:frequency":)"
            << center << R"(}],"annotations":[]})";
    };
    tape("one", 960'000, 7'100'000);
    tape("two", 960'000, 14'100'000);
    tape("slow", 240'000, 3'600'000);

    Rig rig({"--recording", (tapes.path / "one.sigmf-meta").string()});
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const Reply list = phone->call("listRecordings");
    REQUIRE(list.ok);

    struct Step {
        const char* what;
        const char* tape;  // null for the synthetic source at `rate`
        std::int64_t rate;
        std::int64_t center;
    };
    constexpr Step kSteps[] = {
        {"the source it started with", nullptr, 0, 0},
        {"a recording over a live source, another rate", "one", 960'000, 7'100'000},
        {"a recording over a recording, the same rate", "two", 960'000, 14'100'000},
        {"a recording over a recording, another rate", "slow", 240'000, 3'600'000},
        {"a live source over a recording, the same rate", nullptr, 240'000, 0},
        {"a recording over a live source, the same rate", "slow", 240'000, 3'600'000},
        {"a live source over a recording, another rate", nullptr, 2'400'000, 0},
    };
    for (const Step& step : kSteps) {
        INFO(step.what);
        const std::size_t before = phone->event_mark();
        if (step.rate != 0) {
            std::string uri = "synthetic:wideband?rate=" + std::to_string(step.rate) +
                              "&emitters=1&modes=cw&span_low=29950&span_high=30050&seed=4";
            if (step.tape != nullptr) {
                uri.clear();
                for (const Json& item : list.result.get("items").items()) {
                    if (item.get("name").string() == std::string(step.tape) + ".sigmf-meta") {
                        uri = item.get("uri").string();
                    }
                }
            }
            const Reply opened =
                phone->call("openSource", R"({"uri":")" + uri + "\"}", Millis(60'000));
            INFO(opened.code << " " << opened.message);
            REQUIRE(opened.ok);
            CHECK(opened.result.get("rateHz").integer() == step.rate);
        }
        const std::int64_t tone =
            step.rate == 0 ? 100'000 : step.center + (step.tape != nullptr ? step.rate / 8 : 30'000);

        const std::size_t seen = phone->frame_count(FrameType::Spectrum);
        REQUIRE(phone->call("setView", R"({"view":"main","centerHz":)" + std::to_string(tone) +
                                           R"(,"spanHz":50000,"widthPx":400})")
                    .ok);
        CHECK(phone->wait_frames(FrameType::Spectrum, seen + 20, kSoon));
        if (step.tape != nullptr && phone->frame_count(FrameType::Spectrum) > seen) {
            const auto rows = phone->spectrum_rows();
            const auto& px = rows.back().value.px;
            const auto peak = std::ranges::max_element(px) - px.begin();
            CHECK(std::abs(static_cast<int>(peak) - 200) <= 3);
        }

        const Reply added = phone->call(
            "addVrx", R"({"mode":"usb","hz":)" + std::to_string(tone - 1000) + "}");
        INFO(added.code << " " << added.message);
        REQUIRE(added.ok);
        const std::string which =
            R"({"vrx":)" + std::to_string(added.result.get("vrx").integer().value_or(0));
        const std::size_t sound = phone->frame_count(FrameType::Sound);
        const std::size_t passband = phone->frame_count(FrameType::Passband);
        REQUIRE(phone->call("audio", which + R"(,"on":true})").ok);
        REQUIRE(phone->call("passband", which + R"(,"on":true})").ok);
        CHECK(phone->wait_frames(FrameType::Passband, passband + 5, kSoon));
        if (step.tape != nullptr) {
            CHECK(loudness(phone, sound + 15) > 0.005);
        } else {
            CHECK(phone->wait_frames(FrameType::Sound, sound + 50, kSoon));
        }
        CHECK(phone->wait_event(
                       "detections",
                       [&](const Json& j) {
                           return !j.has("error") &&
                                  (step.tape == nullptr ||
                                   std::ranges::any_of(j.get("items").items(), [&](const Json& d) {
                                       return std::abs(d.get("centerHz").integer().value_or(0) -
                                                       tone) < 1000;
                                   }));
                       },
                       kSoon, before)
                  .has_value());
    }
    CHECK(phone->faults().empty());
}

// What a client is told of the loop has to be what the engine does from the
// first word on: the reply and every event of the new source.
TEST_CASE("the loop of one recording is not told of the next", "[session]")
{
    const TempDir tapes;
    for (const char* name : {"one", "two"}) {
        std::ofstream(tapes.path / (std::string(name) + ".sigmf-data"), std::ios::binary)
            << std::string(3 * 240'000 * 4, '\0');
        std::ofstream(tapes.path / (std::string(name) + ".sigmf-meta"), std::ios::binary)
            << R"({"global":{"core:datatype":"ci16_le","core:sample_rate":240000,)"
            << R"("core:version":"1.0.0"},"captures":[{"core:sample_start":0,)"
            << R"("core:frequency":7100000}],"annotations":[]})";
    }
    Rig rig({"--recording", (tapes.path / "one.sigmf-meta").string()});
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    const Reply list = phone->call("listRecordings");
    REQUIRE(list.ok);
    const auto open = [&](const std::string& name) {
        std::string uri;
        for (const Json& item : list.result.get("items").items()) {
            if (item.get("name").string() == name + ".sigmf-meta") {
                uri = item.get("uri").string();
            }
        }
        const Reply opened =
            phone->call("openSource", R"({"uri":")" + uri + "\"}", Millis(60'000));
        INFO(name << ": " << opened.code << " " << opened.message);
        REQUIRE(opened.ok);
        return opened.result;
    };

    for (const bool close_first : {false, true}) {
        for (const char* next : {"one", "two"}) {
            INFO("then " << next << (close_first ? ", closed first" : ""));
            open("one");
            REQUIRE(phone->call("setLoop", R"({"on":true})").ok);
            if (close_first) {
                REQUIRE(phone->call("closeSource", "{}", Millis(30'000)).ok);
            }
            const std::size_t before = phone->event_mark();
            const Json opened = open(next);
            CHECK_FALSE(opened.get("loop").boolean(true));
            const auto epoch = opened.get("epoch").integer();
            // Three seconds long, and over, so the engine does not repeat it.
            CHECK(phone->wait_event(
                           "source",
                           [&](const Json& j) {
                               return j.get("epoch").integer() == epoch &&
                                      !j.get("running").boolean(true);
                           },
                           kSoon, before)
                      .has_value());
            for (const auto& e : phone->events("source", before)) {
                if (e.json.get("epoch").integer() == epoch) {
                    CHECK_FALSE(e.json.get("loop").boolean(true));
                }
            }
        }
    }
}

TEST_CASE("the recording for tests is refused beside a desktop", "[session]")
{
    const TempDir dir;
    const auto says = [&](std::vector<std::string> more) {
        // All else a test gateway has, in case it starts after all.
        std::vector<std::string> args = {"--port", "0", "--listen-loopback", "--state-dir",
                                         (dir.path / "state").string(), "--memories",
                                         (dir.path / "memories.json").string(), "--admin-pipe",
                                         R"(\\.\pipe\Revenant-gateway-test-)" + unique_name()};
        args.insert(args.end(), more.begin(), more.end());
        const Child gateway(REVENANT_GATEWAY_EXE, args, dir.path / "gateway.out");
        CHECK(gateway.ended(kSoon));
        return gateway.output();
    };
    const std::string file = (dir.path / "bare.raw").string();
    CHECK(says({"--recording", file}).contains("--recording needs --no-desktop"));
    CHECK(says({"--no-desktop", "--recording", "bare.raw"}).contains("must be a full path"));
    CHECK(says({"--no-desktop", "--recording"}).contains("needs a value"));
    CHECK_FALSE(std::filesystem::exists(dir.path / "state"));
}

TEST_CASE("a peer in a listed network is let in and one outside is refused", "[session]")
{
    Rig rig;
    Phone phone = rig.pair("Test phone");
    const auto lines = [&](const std::string& text) {
        const std::string log = rig.gateway->output();
        int count = 0;
        for (auto at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) {
            ++count;
        }
        return count;
    };
    CHECK(rig.desktop->call("status").get("networks").size() == 0);
    CHECK_FALSE(rig.lets_in("127.0.0.2"));
    CHECK_FALSE(rig.lets_in("127.0.0.2"));
    CHECK(lines("refused 127.0.0.2 on 127.0.0.1") == 1);

    // Listed on the page: in force at once, for that network and no other.
    CHECK_FALSE(rig.desktop->call("allowNetwork", R"(,"network":"203.0.113.0/24")").exists());
    CHECK(rig.desktop->error.contains("Only private networks"));
    REQUIRE(rig.desktop->call("allowNetwork", R"(,"network":"127.0.0.2/32")").exists());
    CHECK(rig.desktop->call("status").get("networks.0").string() == "127.0.0.2/32");
    REQUIRE(rig.come_back(phone, true, "127.0.0.2").ok);
    CHECK(rig.desktop->call("list").get("items.0.address").string() == "127.0.0.2");
    CHECK_FALSE(rig.lets_in("127.0.0.3"));

    // Listed by the command, in another process: found without a restart.
    REQUIRE(NetworkList(rig.state_dir(), true).add("127.0.0.3/32"));
    const auto deadline = Clock::now() + 15s;
    bool found = false;
    while (!found && Clock::now() < deadline) {
        Sleep(250);
        found = rig.lets_in("127.0.0.3");
    }
    CHECK(found);

    // Taken off again: what only it let in is cut off and stays out.
    REQUIRE(phone->call("streamStats").ok);
    REQUIRE(rig.desktop->call("forgetNetwork", R"(,"network":"127.0.0.2/32")").exists());
    CHECK(phone->wait_closed(kSoon));
    CHECK_FALSE(rig.lets_in("127.0.0.2"));
    CHECK(rig.come_back(phone).ok);
}

TEST_CASE("a gateway told to stop says goodbye", "[session]")
{
    Rig rig;
    const Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    REQUIRE(revenant::gateway::base::signal_gateway(rig.gateway->pid, "Revenant-gateway-stop-") ==
            revenant::gateway::base::StopSignal::Set);
    CHECK(phone->wait_closed(kSoon));
    CHECK(phone->bye_reason() == "stopping");
    CHECK(rig.gateway->ended(kSoon));
}

TEST_CASE("a client that breaks the protocol is cut off", "[session]")
{
    Rig rig;
    Phone phone = rig.pair("Test phone");
    REQUIRE(lease(phone, "held"));
    // A type from a later version is skipped, a gateway's own is not.
    phone->send_frame(9, Bytes(10));
    CHECK(phone->call("foreground", R"({"on":true})").ok);
    phone->send_frame(static_cast<std::uint8_t>(FrameType::Sound), Bytes(10));
    CHECK(phone->wait_closed(kSoon));

    // One that stops reading holds up nobody else.
    REQUIRE(rig.come_back(phone).ok);
    REQUIRE(lease(phone, "held"));
    REQUIRE(phone->call("setView",
                        R"({"view":"main","centerHz":0,"spanHz":2400000,"widthPx":4096})")
                .ok);
    phone->pause(true);
    Sleep(1000);
    CHECK(rig.desktop->call("status").exists());
    const Phone other = rig.pair("Second");
    REQUIRE(other->call("takeOver", "{}", kSoon).ok);
    CHECK(other->call("addVrx", R"({"hz":100000,"mode":"cw"})").ok);
}
