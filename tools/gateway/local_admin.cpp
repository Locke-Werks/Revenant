#include "tools/gateway/local_admin.h"

#include <array>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <sddl.h>

#include "tools/gateway/admin_wire.h"

// Nothing in this file may print or log a line or a piece of one: they carry
// pairing codes.

namespace revenant::gateway {

namespace {

constexpr std::size_t kMaxQueued = kMaxAdminLine * 16;
constexpr DWORD kPipeBuffer = 64 * 1024;

// One desktop is one client. The rest is room for a desktop restarting, and a
// bound on what a program that keeps connecting can hold.
constexpr std::size_t kMaxClients = 16;

// How soon to try again when a new pipe instance could not be made.
constexpr DWORD kListenRetryMs = 1000;

[[nodiscard]] std::vector<std::uint8_t> user_sid(HANDLE token)
{
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<std::uint8_t> buffer(size);
    if (size == 0 || GetTokenInformation(token, TokenUser, buffer.data(), size, &size) == 0) {
        return {};
    }
    PSID user = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    const auto* bytes = static_cast<const std::uint8_t*>(user);
    return std::vector<std::uint8_t>(bytes, bytes + GetLengthSid(user));
}

[[nodiscard]] std::vector<std::uint8_t> own_sid()
{
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == 0) {
        return {};
    }
    std::vector<std::uint8_t> out = user_sid(token);
    CloseHandle(token);
    return out;
}

struct LocalFreeDeleter {
    void operator()(void* memory) const { LocalFree(memory); }
};
using Descriptor = std::unique_ptr<void, LocalFreeDeleter>;

// This user and SYSTEM, protected so nothing is inherited. The owner is named
// because an elevated process otherwise gives its objects to Administrators,
// and an owner may rewrite the DACL.
[[nodiscard]] Descriptor pipe_security(std::vector<std::uint8_t>& user)
{
    LPWSTR text = nullptr;
    if (user.empty() || ConvertSidToStringSidW(user.data(), &text) == 0) {
        return nullptr;
    }
    const std::wstring sid(text);
    LocalFree(text);
    const std::wstring sddl = L"O:" + sid + L"D:P(A;;GA;;;SY)(A;;GRGW;;;" + sid + L")";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                             &descriptor, nullptr) == 0) {
        return nullptr;
    }
    return Descriptor(descriptor);
}

// Whether the program at the other end runs as `user`.
//
// Asked by impersonating it. The kernel took that identity when the pipe was
// opened, so it is the opener's whatever has happened since. The other way,
// GetNamedPipeClientProcessId and then that process's token, is a race: the
// process can exit and its id go to one of the same user before it is opened.
//
// Windows refuses this with ERROR_CANNOT_IMPERSONATE until something has been
// read from the pipe, which is why a client has to speak before it is told
// anything.
//
// The thread's token is read through its pseudo handle and not OpenThreadToken,
// which can be refused by the token's own DACL when the client is elevated and
// this process is not. It is the thread's token and never the effective one,
// which would quietly be our own if there were no impersonation.
[[nodiscard]] bool client_is(HANDLE pipe, std::vector<std::uint8_t>& user)
{
    if (ImpersonateNamedPipeClient(pipe) == 0) {
        return false;
    }
    std::vector<std::uint8_t> client = user_sid(GetCurrentThreadToken());
    if (RevertToSelf() == 0) {
        // Going on would mean acting as whoever connected.
        std::abort();
    }
    return !client.empty() && EqualSid(client.data(), user.data()) != 0;
}

enum class OpKind { Connect, Read, Write };

struct Op : OVERLAPPED {
    explicit Op(OpKind k) : OVERLAPPED{}, kind(k) {}
    void reset() { static_cast<OVERLAPPED&>(*this) = OVERLAPPED{}; }
    OpKind kind;
};

struct Client {
    Client(AdminClientId number, HANDLE handle) : id(number), pipe(handle) {}
    ~Client() { CloseHandle(pipe); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    const AdminClientId id;
    const HANDLE pipe;

    // The pipe thread's alone.
    Op connect{OpKind::Connect};
    Op read{OpKind::Read};
    Op write{OpKind::Write};
    // Operations the kernel still holds pointers into this object for. It is
    // freed only at 0.
    int pending = 0;
    bool announced = false;
    std::array<char, 16 * 1024> buffer{};
    std::string partial;
    std::string writing;

    // Under Impl::mutex.
    bool connected = false;
    bool closing = false;
    bool overrun = false;
    // While AdminHandler::connected runs. What is broadcast meanwhile is held,
    // so what the handler sends from there is first on the connection.
    bool greeting = false;
    std::deque<std::string> queue;
    std::deque<std::string> held;
    std::size_t queued = 0;
};

}  // namespace

// One thread and one completion port. Every operation on a pipe is started and
// finished on that thread; send() and broadcast() only queue and post a wake,
// which is what keeps them from ever waiting for a client.
struct LocalAdmin::Impl {
    std::wstring name;
    AdminHandler& handler;
    std::vector<std::uint8_t> user;
    Descriptor security;
    HANDLE port = nullptr;
    std::thread thread;

    std::mutex mutex;
    // Changed only by the pipe thread, and by it only under the mutex.
    std::map<AdminClientId, std::unique_ptr<Client>> clients;
    bool stopping = false;

    // The pipe thread's alone, apart from start() before there is one.
    Client* listener = nullptr;
    AdminClientId next_id = 1;

    Impl(std::wstring pipe_name, AdminHandler& h) : name(std::move(pipe_name)), handler(h) {}

    ~Impl()
    {
        if (thread.joinable()) {
            {
                const std::lock_guard lock(mutex);
                stopping = true;
            }
            wake();
            thread.join();
        }
        // Only a start() that failed leaves one here, with nothing pending.
        clients.clear();
        if (port != nullptr) {
            CloseHandle(port);
        }
    }

    void wake() const { PostQueuedCompletionStatus(port, 0, 0, nullptr); }

    // Makes the next pipe instance. 0, or the Windows error.
    [[nodiscard]] DWORD create_instance()
    {
        SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), security.get(), FALSE};
        DWORD open = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
        // Holding any instance keeps the name ours. Holding none, the name has
        // to be won again.
        if (clients.empty()) {
            open |= FILE_FLAG_FIRST_PIPE_INSTANCE;
        }
        HANDLE pipe = CreateNamedPipeW(
            name.c_str(), open,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES, kPipeBuffer, kPipeBuffer, 0, &attributes);
        if (pipe == INVALID_HANDLE_VALUE) {
            return GetLastError();
        }
        auto client = std::make_unique<Client>(next_id++, pipe);
        if (CreateIoCompletionPort(pipe, port, reinterpret_cast<ULONG_PTR>(client.get()), 0) ==
            nullptr) {
            return GetLastError();
        }
        listener = client.get();
        const std::lock_guard lock(mutex);
        clients.emplace(client->id, std::move(client));
        return 0;
    }

    void listen()
    {
        if (listener != nullptr || clients.size() >= kMaxClients || create_instance() != 0) {
            return;
        }
        arm_listener();
    }

    void arm_listener()
    {
        Client& client = *listener;
        client.connect.reset();
        client.pending = 1;
        if (ConnectNamedPipe(client.pipe, &client.connect) != 0) {
            return;
        }
        const DWORD error = GetLastError();
        if (error == ERROR_IO_PENDING) {
            return;
        }
        if (error == ERROR_PIPE_CONNECTED || error == ERROR_NO_DATA) {
            // A client was here first and perhaps has gone again. Nothing is
            // queued for that, so it is queued here and takes the usual way.
            PostQueuedCompletionStatus(port, 0, reinterpret_cast<ULONG_PTR>(&client),
                                       &client.connect);
            return;
        }
        client.pending = 0;
        listener = nullptr;
        drop(client);
    }

    // Ends a client. It is freed here, or by the last of its operations to
    // come back, so the caller must not touch it afterwards.
    void drop(Client& client)
    {
        bool first = false;
        {
            const std::lock_guard lock(mutex);
            first = !client.closing;
            client.closing = true;
            client.connected = false;
            client.queue.clear();
            client.held.clear();
        }
        if (first) {
            CancelIoEx(client.pipe, nullptr);
            if (client.announced) {
                handler.disconnected(client.id);
            }
        }
        if (client.pending == 0) {
            std::unique_ptr<Client> gone;
            {
                const std::lock_guard lock(mutex);
                const auto found = clients.find(client.id);
                gone = std::move(found->second);
                clients.erase(found);
            }
        }
    }

    [[nodiscard]] bool start_read(Client& client)
    {
        client.read.reset();
        ++client.pending;
        if (ReadFile(client.pipe, client.buffer.data(), static_cast<DWORD>(client.buffer.size()),
                     nullptr, &client.read) != 0 ||
            GetLastError() == ERROR_IO_PENDING) {
            return true;
        }
        --client.pending;
        return false;
    }

    // Starts the next write if there is one and none is under way.
    [[nodiscard]] bool start_write(Client& client)
    {
        if (!client.writing.empty()) {
            return true;
        }
        {
            const std::lock_guard lock(mutex);
            if (client.queue.empty()) {
                return true;
            }
            client.writing = std::move(client.queue.front());
            client.queue.pop_front();
        }
        client.write.reset();
        ++client.pending;
        if (WriteFile(client.pipe, client.writing.data(),
                      static_cast<DWORD>(client.writing.size()), nullptr, &client.write) != 0 ||
            GetLastError() == ERROR_IO_PENDING) {
            return true;
        }
        --client.pending;
        return false;
    }

    void on_connected(Client& client, bool ok)
    {
        listener = nullptr;
        // The next instance before anything else, so there is always one to
        // connect to and the name never goes free.
        if (!is_stopping()) {
            listen();
        }
        if (!ok || is_closing(client) || !start_read(client)) {
            drop(client);
        }
    }

    // Tells the handler about a client, once it is known to be this user.
    [[nodiscard]] bool admit(Client& client)
    {
        if (!client_is(client.pipe, user)) {
            return false;
        }
        {
            const std::lock_guard lock(mutex);
            client.connected = true;
            client.greeting = true;
        }
        client.announced = true;
        handler.connected(client.id);
        {
            const std::lock_guard lock(mutex);
            client.greeting = false;
            for (std::string& line : client.held) {
                client.queue.push_back(std::move(line));
            }
            client.held.clear();
        }
        return start_write(client);
    }

    void on_read(Client& client, bool ok, std::size_t bytes)
    {
        if (!ok || is_closing(client) || (!client.announced && !admit(client)) ||
            !take_lines(client, std::string_view(client.buffer.data(), bytes)) ||
            !start_read(client)) {
            drop(client);
        }
    }

    // False when the client has to go.
    [[nodiscard]] bool take_lines(Client& client, std::string_view data)
    {
        while (!data.empty()) {
            const std::size_t end = data.find('\n');
            const std::string_view piece = data.substr(0, end);
            if (client.partial.size() + piece.size() > kMaxAdminLine) {
                return false;
            }
            if (end == std::string_view::npos) {
                client.partial.append(piece);
                return true;
            }
            data.remove_prefix(end + 1);
            if (client.partial.empty()) {
                if (!piece.empty()) {
                    handler.line(client.id, piece);
                }
            } else {
                client.partial.append(piece);
                const std::string whole = std::exchange(client.partial, {});
                handler.line(client.id, whole);
            }
            const std::lock_guard lock(mutex);
            if (client.overrun || stopping) {
                return false;
            }
        }
        return true;
    }

    void on_written(Client& client, bool ok)
    {
        {
            const std::lock_guard lock(mutex);
            client.queued -= client.writing.size();
        }
        client.writing.clear();
        if (!ok || is_closing(client) || !start_write(client)) {
            drop(client);
        }
    }

    [[nodiscard]] bool is_closing(Client& client)
    {
        const std::lock_guard lock(mutex);
        return client.closing || client.overrun;
    }

    [[nodiscard]] bool is_stopping()
    {
        const std::lock_guard lock(mutex);
        return stopping;
    }

    // Queues are filled by any thread; this is where they are acted on.
    void on_wake()
    {
        std::vector<Client*> writers;
        std::vector<Client*> doomed;
        {
            const std::lock_guard lock(mutex);
            for (const auto& [id, client] : clients) {
                if (client->closing) {
                    continue;
                }
                if (stopping || client->overrun) {
                    doomed.push_back(client.get());
                } else if (client->connected && !client->queue.empty()) {
                    writers.push_back(client.get());
                }
            }
        }
        for (Client* client : writers) {
            if (!start_write(*client)) {
                drop(*client);
            }
        }
        for (Client* client : doomed) {
            drop(*client);
        }
    }

    void run()
    {
        for (;;) {
            if (is_stopping()) {
                if (clients.empty()) {
                    return;
                }
            } else {
                listen();
            }
            const bool retry = listener == nullptr && clients.size() < kMaxClients;
            DWORD bytes = 0;
            ULONG_PTR key = 0;
            OVERLAPPED* overlapped = nullptr;
            const bool ok = GetQueuedCompletionStatus(port, &bytes, &key, &overlapped,
                                                      retry ? kListenRetryMs : INFINITE) != 0;
            if (overlapped == nullptr) {
                if (ok) {
                    on_wake();
                }
                continue;
            }
            Client& client = *reinterpret_cast<Client*>(key);
            --client.pending;
            switch (static_cast<Op*>(overlapped)->kind) {
                case OpKind::Connect: on_connected(client, ok); break;
                case OpKind::Read: on_read(client, ok, bytes); break;
                case OpKind::Write: on_written(client, ok); break;
            }
        }
    }

    // Under the mutex.
    static void enqueue(Client& client, std::string line, bool hold)
    {
        if (!client.connected || client.overrun) {
            return;
        }
        client.queued += line.size();
        if (client.queued > kMaxQueued) {
            client.overrun = true;
            client.queue.clear();
            client.held.clear();
            return;
        }
        (hold ? client.held : client.queue).push_back(std::move(line));
    }
};

LocalAdmin::LocalAdmin(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

LocalAdmin::~LocalAdmin() = default;

Expected<std::unique_ptr<LocalAdmin>> LocalAdmin::start(std::wstring pipe_name,
                                                        AdminHandler& handler)
{
    auto impl = std::make_unique<Impl>(std::move(pipe_name), handler);
    impl->user = own_sid();
    impl->security = pipe_security(impl->user);
    if (!impl->security) {
        return fail("could not work out which account may use the gateway's local pipe",
                    static_cast<long long>(GetLastError()));
    }
    impl->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (impl->port == nullptr) {
        return fail("could not start the gateway's local pipe",
                    static_cast<long long>(GetLastError()));
    }
    if (const DWORD error = impl->create_instance(); error != 0) {
        // What FILE_FLAG_FIRST_PIPE_INSTANCE says when the name is taken.
        if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY) {
            return fail("another program already has the gateway's local pipe",
                        static_cast<long long>(error));
        }
        return fail("could not create the gateway's local pipe (Windows error " +
                        std::to_string(error) + ")",
                    static_cast<long long>(error));
    }
    impl->thread = std::thread([raw = impl.get()] {
        raw->arm_listener();
        raw->run();
    });
    return std::unique_ptr<LocalAdmin>(new LocalAdmin(std::move(impl)));
}

void LocalAdmin::send(AdminClientId client, std::string line)
{
    line.push_back('\n');
    {
        const std::lock_guard lock(impl_->mutex);
        const auto found = impl_->clients.find(client);
        if (found == impl_->clients.end()) {
            return;
        }
        Impl::enqueue(*found->second, std::move(line), false);
    }
    impl_->wake();
}

void LocalAdmin::broadcast(std::string line)
{
    line.push_back('\n');
    {
        const std::lock_guard lock(impl_->mutex);
        for (const auto& [id, client] : impl_->clients) {
            Impl::enqueue(*client, line, client->greeting);
        }
    }
    impl_->wake();
}

}  // namespace revenant::gateway
