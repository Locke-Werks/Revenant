// The local pipe, with real pipes. Each case has a name of its own, so none can
// meet another's, a second copy of this program's, or a running gateway's.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <aclapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/admin_wire.h"
#include "tools/gateway/local_admin.h"

namespace {

using namespace revenant::gateway;
using Clock = std::chrono::steady_clock;

constexpr auto kPatience = std::chrono::seconds(20);

[[nodiscard]] std::wstring unique_pipe()
{
    static std::atomic<unsigned> counter{0};
    return L"\\\\.\\pipe\\Revenant-gateway-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(counter.fetch_add(1));
}

// Records what it is told, and answers through `admin` when one is set.
class Recorder final : public AdminHandler {
public:
    void connected(AdminClientId client) override
    {
        if (on_connected) {
            on_connected(client);
        }
        const std::lock_guard lock(mutex_);
        connected_.push_back(client);
        changed_.notify_all();
    }

    void line(AdminClientId client, std::string_view text) override
    {
        if (on_line) {
            on_line(client, std::string(text));
        }
        const std::lock_guard lock(mutex_);
        lines_.emplace_back(client, text);
        changed_.notify_all();
    }

    void disconnected(AdminClientId client) override
    {
        const std::lock_guard lock(mutex_);
        disconnected_.push_back(client);
        changed_.notify_all();
    }

    [[nodiscard]] bool wait_connected(std::size_t count)
    {
        return wait([&] { return connected_.size() >= count; });
    }
    [[nodiscard]] bool wait_disconnected(std::size_t count)
    {
        return wait([&] { return disconnected_.size() >= count; });
    }
    [[nodiscard]] bool wait_lines(std::size_t count)
    {
        return wait([&] { return lines_.size() >= count; });
    }

    [[nodiscard]] std::vector<AdminClientId> all_connected()
    {
        const std::lock_guard lock(mutex_);
        return connected_;
    }
    [[nodiscard]] std::vector<AdminClientId> all_disconnected()
    {
        const std::lock_guard lock(mutex_);
        return disconnected_;
    }
    [[nodiscard]] std::vector<std::string> all_lines()
    {
        const std::lock_guard lock(mutex_);
        std::vector<std::string> out;
        for (const auto& [client, text] : lines_) {
            out.push_back(text);
        }
        return out;
    }

    // Set before the server starts, or while it cannot be calling.
    std::function<void(AdminClientId)> on_connected;
    std::function<void(AdminClientId, std::string)> on_line;

private:
    template <class Predicate>
    [[nodiscard]] bool wait(Predicate predicate)
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, kPatience, predicate);
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<AdminClientId> connected_;
    std::vector<AdminClientId> disconnected_;
    std::vector<std::pair<AdminClientId, std::string>> lines_;
};

class PipeClient {
public:
    explicit PipeClient(const std::wstring& name, DWORD quality = 0, bool speak = true)
    {
        const auto deadline = Clock::now() + kPatience;
        do {
            pipe_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, quality, nullptr);
            // Busy between one client connecting and the next instance.
            if (pipe_ != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) {
                break;
            }
            WaitNamedPipeW(name.c_str(), 50);
        } while (Clock::now() < deadline);
        // The server says nothing to a client that has not spoken.
        if (open() && speak) {
            (void)write("\n");
        }
    }
    ~PipeClient() { close(); }
    PipeClient(const PipeClient&) = delete;
    PipeClient& operator=(const PipeClient&) = delete;

    [[nodiscard]] bool open() const { return pipe_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE handle() const { return pipe_; }

    void close()
    {
        if (open()) {
            CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
    }

    [[nodiscard]] bool write(std::string_view bytes) const
    {
        DWORD written = 0;
        return WriteFile(pipe_, bytes.data(), static_cast<DWORD>(bytes.size()), &written,
                         nullptr) != 0 &&
               written == bytes.size();
    }

    // The next line, or nothing when the pipe ends or patience does. It looks
    // before it reads, so a missing line fails a test and does not hang it.
    [[nodiscard]] std::optional<std::string> read_line()
    {
        const auto deadline = Clock::now() + kPatience;
        for (;;) {
            if (const auto end = text_.find('\n'); end != std::string::npos) {
                std::string line = text_.substr(0, end);
                text_.erase(0, end + 1);
                return line;
            }
            DWORD ready = 0;
            if (PeekNamedPipe(pipe_, nullptr, 0, nullptr, &ready, nullptr) == 0 ||
                Clock::now() > deadline) {
                return std::nullopt;
            }
            if (ready == 0) {
                Sleep(1);
                continue;
            }
            std::string more(ready, '\0');
            DWORD read = 0;
            if (ReadFile(pipe_, more.data(), ready, &read, nullptr) == 0) {
                return std::nullopt;
            }
            text_.append(more, 0, read);
        }
    }

    [[nodiscard]] bool wait_ended()
    {
        const auto deadline = Clock::now() + kPatience;
        while (Clock::now() < deadline) {
            if (PeekNamedPipe(pipe_, nullptr, 0, nullptr, nullptr, nullptr) == 0) {
                return true;
            }
            Sleep(1);
        }
        return false;
    }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    std::string text_;
};

[[nodiscard]] std::unique_ptr<LocalAdmin> start(const std::wstring& name, AdminHandler& handler)
{
    auto admin = LocalAdmin::start(name, handler);
    if (!admin) {
        FAIL(admin.error().message);
    }
    return std::move(*admin);
}

// Answers every line with "re:" and the line. The handler may be called before
// start() has returned, so the server is handed over under a lock.
struct Echo {
    std::wstring name = unique_pipe();
    Recorder recorder;
    std::mutex mutex;
    std::unique_ptr<LocalAdmin> admin;

    Echo()
    {
        recorder.on_line = [this](AdminClientId client, const std::string& text) {
            LocalAdmin* server = nullptr;
            {
                const std::lock_guard lock(mutex);
                server = admin.get();
            }
            server->send(client, "re:" + text);
        };
        const std::lock_guard lock(mutex);
        admin = start(name, recorder);
    }
};

}  // namespace

TEST_CASE("a request is answered on its own connection", "[gateway][admin]")
{
    Echo server;
    PipeClient one(server.name);
    REQUIRE(one.open());
    PipeClient two(server.name);
    REQUIRE(two.open());

    REQUIRE(two.write("from two\n"));
    REQUIRE(one.write("from one\n\nand again\n"));
    CHECK(two.read_line() == "re:from two");
    CHECK(one.read_line() == "re:from one");
    CHECK(one.read_line() == "re:and again");
    CHECK(server.recorder.all_lines().size() == 3);

    const auto ids = server.recorder.all_connected();
    REQUIRE(ids.size() == 2);
    CHECK(ids[0] != ids[1]);
}

TEST_CASE("a client leaving is told once and frees its place", "[gateway][admin]")
{
    Echo server;
    // More in turn than there are places at once.
    for (std::size_t i = 1; i <= 40; ++i) {
        PipeClient client(server.name);
        REQUIRE(client.open());
        REQUIRE(client.write("hello\n"));
        REQUIRE(client.read_line() == "re:hello");
        client.close();
        REQUIRE(server.recorder.wait_disconnected(i));
    }
    CHECK(server.recorder.all_connected() == server.recorder.all_disconnected());
    // Nobody is there any more, and that is not an error.
    server.admin->send(1, "gone");
    server.admin->send(9999, "never was");
    server.admin->broadcast("nobody");
}

TEST_CASE("a line sent just before hanging up still arrives", "[gateway][admin]")
{
    Echo server;
    {
        const PipeClient client(server.name);
        REQUIRE(client.open());
        REQUIRE(client.write("last words\nunfinished"));
    }
    REQUIRE(server.recorder.wait_disconnected(1));
    CHECK(server.recorder.all_lines() == std::vector<std::string>{"last words"});
}

TEST_CASE("a broadcast reaches everyone", "[gateway][admin]")
{
    Echo server;
    PipeClient one(server.name);
    PipeClient two(server.name);
    REQUIRE(server.recorder.wait_connected(2));
    server.admin->broadcast("news");
    CHECK(one.read_line() == "news");
    CHECK(two.read_line() == "news");
}

TEST_CASE("what connected() sends is first on the connection", "[gateway][admin]")
{
    const std::wstring name = unique_pipe();
    Recorder recorder;
    std::mutex mutex;
    std::unique_ptr<LocalAdmin> admin;
    recorder.on_connected = [&](AdminClientId client) {
        const std::lock_guard lock(mutex);
        // Another thread's news arriving while the greeting is being made.
        admin->broadcast("news");
        admin->send(client, "greeting");
    };
    {
        const std::lock_guard lock(mutex);
        admin = start(name, recorder);
    }
    PipeClient client(name);
    CHECK(client.read_line() == "greeting");
    CHECK(client.read_line() == "news");
}

TEST_CASE("a line may come in pieces and pieces may hold many lines", "[gateway][admin]")
{
    Echo server;
    PipeClient client(server.name);
    REQUIRE(client.open());
    for (const char* piece : {"sp", "l", "it", "\nsec", "ond\nthird\nfo", "urth", "\n"}) {
        REQUIRE(client.write(piece));
        Sleep(5);
    }
    CHECK(client.read_line() == "re:split");
    CHECK(client.read_line() == "re:second");
    CHECK(client.read_line() == "re:third");
    CHECK(client.read_line() == "re:fourth");
}

TEST_CASE("the longest line passes and one byte more ends the client", "[gateway][admin]")
{
    Echo server;
    PipeClient good(server.name);
    PipeClient bad(server.name);
    PipeClient endless(server.name);
    REQUIRE(server.recorder.wait_connected(3));

    const std::string longest(kMaxAdminLine, 'a');
    REQUIRE(good.write(longest + "\n"));
    REQUIRE(server.recorder.wait_lines(1));
    CHECK(server.recorder.all_lines().front() == longest);
    CHECK(good.read_line() == "re:" + longest);

    // The write itself may fail when the server hangs up in the middle of it.
    (void)bad.write(longest + "b\n");
    CHECK(bad.wait_ended());
    // Ended without waiting for a newline that need never come.
    (void)endless.write(longest + "b");
    CHECK(endless.wait_ended());

    REQUIRE(server.recorder.wait_disconnected(2));
    CHECK(server.recorder.all_lines().size() == 1);
    REQUIRE(good.write("still here\n"));
    CHECK(good.read_line() == "re:still here");
}

TEST_CASE("a client that never reads holds nobody up and is dropped", "[gateway][admin]")
{
    Echo server;
    const PipeClient deaf(server.name);
    REQUIRE(server.recorder.wait_connected(1));
    const AdminClientId deaf_id = server.recorder.all_connected().front();
    PipeClient other(server.name);
    REQUIRE(server.recorder.wait_connected(2));

    // Under the limit it is only slow, and is kept.
    const std::string line(kMaxAdminLine / 2, 'x');
    for (int i = 0; i < 20; ++i) {
        server.admin->send(deaf_id, line);
    }
    REQUIRE(other.write("ping\n"));
    CHECK(other.read_line() == "re:ping");
    CHECK(server.recorder.all_disconnected().empty());

    for (int i = 0; i < 20; ++i) {
        server.admin->send(deaf_id, line);
    }
    REQUIRE(server.recorder.wait_disconnected(1));
    CHECK(server.recorder.all_disconnected() == std::vector<AdminClientId>{deaf_id});
    REQUIRE(other.write("pong\n"));
    CHECK(other.read_line() == "re:pong");
}

TEST_CASE("a queue of many lines arrives whole and in order", "[gateway][admin]")
{
    Echo server;
    PipeClient client(server.name);
    REQUIRE(server.recorder.wait_connected(1));
    const std::string padding(1000, '.');
    for (int i = 0; i < 2000; ++i) {
        server.admin->broadcast(std::to_string(i) + padding);
    }
    for (int i = 0; i < 2000; ++i) {
        REQUIRE(client.read_line() == std::to_string(i) + padding);
    }
}

TEST_CASE("the name can be held only once", "[gateway][admin]")
{
    const std::wstring name = unique_pipe();
    Recorder first;
    Recorder second;
    auto admin = start(name, first);
    CHECK_FALSE(LocalAdmin::start(name, second).has_value());
    {
        // Still so while a client is on it.
        const PipeClient client(name);
        REQUIRE(first.wait_connected(1));
        CHECK_FALSE(LocalAdmin::start(name, second).has_value());
    }
    admin.reset();
    CHECK(LocalAdmin::start(name, second).has_value());
    CHECK(second.all_connected().empty());
}

TEST_CASE("a pipe somebody else made first is not joined", "[gateway][admin]")
{
    const std::wstring name = unique_pipe();
    HANDLE squatter = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE,
                                       PIPE_UNLIMITED_INSTANCES, 0, 0, 0, nullptr);
    REQUIRE(squatter != INVALID_HANDLE_VALUE);
    Recorder recorder;
    CHECK_FALSE(LocalAdmin::start(name, recorder).has_value());
    CloseHandle(squatter);
}

TEST_CASE("the server can go with clients connected", "[gateway][admin]")
{
    Echo server;
    PipeClient idle(server.name);
    PipeClient deaf(server.name);
    PipeClient halfway(server.name);
    REQUIRE(server.recorder.wait_connected(3));
    REQUIRE(halfway.write("no newline yet"));
    // A write that cannot finish is under way when it goes.
    server.admin->broadcast(std::string(kMaxAdminLine, 'x'));

    // The pointer is cleared only after the destructor is done, because the
    // pipe's thread may still be reading it.
    delete server.admin.get();
    (void)server.admin.release();

    auto gone = server.recorder.all_disconnected();
    std::ranges::sort(gone);
    CHECK(gone == server.recorder.all_connected());
    CHECK(deaf.wait_ended());
    // Nobody is serving the name any more.
    CHECK_FALSE(PipeClient(server.name).open());
}

TEST_CASE("starting and stopping at once is clean", "[gateway][admin]")
{
    for (int i = 0; i < 50; ++i) {
        const std::wstring name = unique_pipe();
        Recorder recorder;
        auto admin = start(name, recorder);
        const PipeClient client(name);
        admin->broadcast("x");
        admin.reset();
        CHECK(recorder.all_connected() == recorder.all_disconnected());
    }
}

TEST_CASE("a client is told nothing until it has spoken", "[gateway][admin]")
{
    Echo server;
    PipeClient silent(server.name, 0, false);
    PipeClient other(server.name);
    REQUIRE(server.recorder.wait_connected(1));
    server.admin->broadcast("early");
    CHECK(other.read_line() == "early");
    CHECK(server.recorder.all_connected().size() == 1);

    REQUIRE(silent.write("\n"));
    REQUIRE(server.recorder.wait_connected(2));
    server.admin->broadcast("late");
    CHECK(silent.read_line() == "late");
}

TEST_CASE("a client that will not say who it is is refused", "[gateway][admin]")
{
    // The DACL lets this one in, being the same user. Opened anonymously, its
    // token names nobody, so only the check on the token can refuse it.
    Echo server;
    PipeClient hidden(server.name, SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS);
    REQUIRE(hidden.open());
    CHECK(hidden.wait_ended());

    // Identification is enough to be known by, and nothing more is asked for.
    PipeClient known(server.name, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION);
    REQUIRE(known.write("hello\n"));
    CHECK(known.read_line() == "re:hello");
    CHECK(server.recorder.all_connected().size() == 1);
}

TEST_CASE("the pipe is this user's and SYSTEM's alone", "[gateway][admin]")
{
    Echo server;
    const PipeClient client(server.name);
    REQUIRE(client.open());

    HANDLE token = nullptr;
    REQUIRE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0);
    std::vector<unsigned char> user(256);
    DWORD size = static_cast<DWORD>(user.size());
    const BOOL read = GetTokenInformation(token, TokenUser, user.data(), size, &size);
    CloseHandle(token);
    REQUIRE(read != 0);
    PSID self = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    REQUIRE(GetSecurityInfo(client.handle(), SE_KERNEL_OBJECT,
                            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
                            &dacl, nullptr, &descriptor) == ERROR_SUCCESS);
    CHECK(EqualSid(owner, self) != 0);
    REQUIRE(dacl != nullptr);
    CHECK(dacl->AceCount == 2);
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* raw = nullptr;
        REQUIRE(GetAce(dacl, i, &raw) != 0);
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
        CHECK(ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE);
        PSID sid = &ace->SidStart;
        CHECK((EqualSid(sid, self) != 0 || IsWellKnownSid(sid, WinLocalSystemSid) != 0));
    }
    LocalFree(descriptor);
}
