#include "models/phones_windows.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include "tools/gateway/admin_wire.h"

namespace revenant::ui {
namespace {

// How long between tries for a pipe nobody has. Only while the page is on
// screen, so it is set by how soon a gateway that has just started should
// show up.
constexpr DWORD kRetryMs = 500;

// The gateway never waits for a client, so a write that takes this long is one
// nobody is reading.
constexpr DWORD kWriteMs = 5'000;

constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kApprovedKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE handle) : handle_(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
    ~Handle()
    {
        if (handle_ != nullptr) {
            CloseHandle(handle_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    [[nodiscard]] HANDLE get() const { return handle_; }
    [[nodiscard]] explicit operator bool() const { return handle_ != nullptr; }

private:
    HANDLE handle_ = nullptr;
};

// The TOKEN_USER of a process, whose SID points into the same buffer.
[[nodiscard]] std::vector<std::byte> process_user(HANDLE process)
{
    HANDLE raw = nullptr;
    if (OpenProcessToken(process, TOKEN_QUERY, &raw) == 0) {
        return {};
    }
    const Handle token(raw);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    std::vector<std::byte> buffer(size);
    if (size == 0 ||
        GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size) == 0) {
        return {};
    }
    return buffer;
}

[[nodiscard]] bool server_is_this_user(HANDLE pipe)
{
    ULONG pid = 0;
    if (GetNamedPipeServerProcessId(pipe, &pid) == 0) {
        return false;
    }
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) {
        return false;
    }
    const std::vector<std::byte> theirs = process_user(process.get());
    const std::vector<std::byte> ours = process_user(GetCurrentProcess());
    if (theirs.empty() || ours.empty()) {
        return false;
    }
    return EqualSid(reinterpret_cast<const TOKEN_USER*>(theirs.data())->User.Sid,
                    reinterpret_cast<const TOKEN_USER*>(ours.data())->User.Sid) != 0;
}

[[nodiscard]] std::string windows_words(DWORD error)
{
    std::array<wchar_t, 512> text{};
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK,
        nullptr, error, 0, text.data(), static_cast<DWORD>(text.size()), nullptr);
    std::string out;
    if (length > 0) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(length),
                                              nullptr, 0, nullptr, nullptr);
        out.resize(static_cast<std::size_t>(bytes));
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(length), out.data(), bytes,
                            nullptr, nullptr);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    return out.empty() ? "error " + std::to_string(error) : out;
}

}  // namespace

std::wstring gateway_pipe_name()
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return gateway::admin_pipe_name(session, gateway::kGatewayPort);
}

// ---------------------------------------------------------------------------
// The pipe
// ---------------------------------------------------------------------------

struct PhonesPipe::Impl {
    std::wstring name;
    Events events;

    Handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};

    std::mutex mutex;
    std::vector<std::string> queue;
    bool connected = false;

    std::thread thread;

    [[nodiscard]] std::vector<std::string> take_queue()
    {
        const std::lock_guard lock(mutex);
        return std::exchange(queue, {});
    }

    void set_connected(bool on)
    {
        const std::lock_guard lock(mutex);
        connected = on;
        queue.clear();
    }

    void run()
    {
        GatewayLink said = GatewayLink::Connecting;
        const auto say = [&](GatewayLink now) {
            if (now != said) {
                said = now;
                events.state(now);
            }
        };
        while (WaitForSingleObject(quit.get(), 0) != WAIT_OBJECT_0) {
            // SECURITY_IDENTIFICATION: a server may ask who this is and may
            // not open anything as them.
            const Handle pipe(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                          OPEN_EXISTING,
                                          FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT |
                                              SECURITY_IDENTIFICATION,
                                          nullptr));
            const DWORD error = pipe ? ERROR_SUCCESS : GetLastError();
            if (pipe && server_is_this_user(pipe.get())) {
                set_connected(true);
                say(GatewayLink::Connected);
                talk(pipe.get());
                set_connected(false);
                if (WaitForSingleObject(quit.get(), 0) == WAIT_OBJECT_0) {
                    return;
                }
                // Said even when the next try succeeds at once: the lines of
                // the old connection, and any code on it, are over.
                say(GatewayLink::Connecting);
            } else if (pipe || error == ERROR_ACCESS_DENIED) {
                say(GatewayLink::Refused);
            } else if (error != ERROR_PIPE_BUSY) {
                // Busy is a gateway between two clients, so what was last said
                // still holds.
                say(GatewayLink::Absent);
            }
            WaitForSingleObject(quit.get(), kRetryMs);
        }
    }

    // Reads and writes until the pipe closes or this object does.
    void talk(HANDLE pipe)
    {
        const Handle read_done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        const Handle write_done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        std::vector<char> buffer(16 * 1024);
        PipeLines splitter;
        std::vector<std::string> lines;

        OVERLAPPED reading{};
        bool read_pending = false;
        const auto stop_reading = [&] {
            if (read_pending) {
                // The buffer is Windows' until the read is over.
                DWORD got = 0;
                CancelIoEx(pipe, &reading);
                GetOverlappedResult(pipe, &reading, &got, TRUE);
                read_pending = false;
            }
        };

        while (true) {
            if (!read_pending) {
                reading = {};
                reading.hEvent = read_done.get();
                if (ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), nullptr,
                             &reading) == 0 &&
                    GetLastError() != ERROR_IO_PENDING) {
                    return;
                }
                read_pending = true;
            }

            const std::array<HANDLE, 3> waits{quit.get(), read_done.get(), wake.get()};
            const DWORD woke = WaitForMultipleObjects(static_cast<DWORD>(waits.size()),
                                                      waits.data(), FALSE, INFINITE);
            if (woke == WAIT_OBJECT_0 + 1) {
                DWORD got = 0;
                read_pending = false;
                if (GetOverlappedResult(pipe, &reading, &got, FALSE) == 0) {
                    return;
                }
                lines.clear();
                const bool good = splitter.feed(std::string_view(buffer.data(), got), lines);
                for (std::string& line : lines) {
                    events.line(std::move(line));
                }
                if (!good) {
                    return;
                }
            } else if (woke == WAIT_OBJECT_0 + 2) {
                for (const std::string& line : take_queue()) {
                    if (!write_all(pipe, write_done.get(), line)) {
                        stop_reading();
                        return;
                    }
                }
            } else {
                stop_reading();
                return;
            }
        }
    }

    [[nodiscard]] bool write_all(HANDLE pipe, HANDLE done, std::string_view bytes) const
    {
        while (!bytes.empty()) {
            OVERLAPPED writing{};
            writing.hEvent = done;
            if (WriteFile(pipe, bytes.data(), static_cast<DWORD>(bytes.size()), nullptr,
                          &writing) == 0 &&
                GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            const std::array<HANDLE, 2> waits{done, quit.get()};
            const bool finished =
                WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE,
                                       kWriteMs) == WAIT_OBJECT_0;
            if (!finished) {
                CancelIoEx(pipe, &writing);
            }
            DWORD wrote = 0;
            if (GetOverlappedResult(pipe, &writing, &wrote, TRUE) == 0 || !finished ||
                wrote == 0) {
                return false;
            }
            bytes.remove_prefix(wrote);
        }
        return true;
    }
};

PhonesPipe::PhonesPipe(std::wstring name, Events events) : impl_(std::make_unique<Impl>())
{
    impl_->name = std::move(name);
    impl_->events = std::move(events);
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
}

PhonesPipe::~PhonesPipe()
{
    SetEvent(impl_->quit.get());
    impl_->thread.join();
}

void PhonesPipe::send(std::string line)
{
    {
        const std::lock_guard lock(impl_->mutex);
        if (!impl_->connected) {
            return;
        }
        line.push_back('\n');
        impl_->queue.push_back(std::move(line));
    }
    SetEvent(impl_->wake.get());
}

// ---------------------------------------------------------------------------
// Programs
// ---------------------------------------------------------------------------

bool mutex_exists(const std::wstring& name)
{
    const Handle mutex(OpenMutexW(SYNCHRONIZE, FALSE, name.c_str()));
    // One this process may not open is there all the same.
    return mutex || GetLastError() == ERROR_ACCESS_DENIED;
}

bool raised_by_uac()
{
    HANDLE raw = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw) == 0) {
        return false;
    }
    const Handle token(raw);
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD size = 0;
    return GetTokenInformation(token.get(), TokenElevationType, &type, sizeof type, &size) != 0 &&
           type == TokenElevationTypeFull;
}

StartedProcess::~StartedProcess() { forget(); }

void StartedProcess::forget()
{
    if (process_ != nullptr) {
        CloseHandle(process_);
        process_ = nullptr;
    }
}

std::string StartedProcess::start(const std::filesystem::path& program,
                                  const std::wstring& arguments)
{
    forget();
    std::wstring command = run_command(program.wstring());
    if (!arguments.empty()) {
        command += L" " + arguments;
    }
    const std::wstring folder = program.parent_path().wstring();
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION made{};

    // Out of any job this program is in, so that closing whatever started this
    // window does not take the gateway with it. A job may refuse that, and
    // then inside it is better than not at all.
    bool ok = false;
    for (const DWORD away : {DWORD{CREATE_BREAKAWAY_FROM_JOB}, DWORD{0}}) {
        ok = CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | away, nullptr,
                            folder.c_str(), &startup, &made) != 0;
        if (ok || GetLastError() != ERROR_ACCESS_DENIED) {
            break;
        }
    }
    if (!ok) {
        return windows_words(GetLastError());
    }
    CloseHandle(made.hThread);
    process_ = made.hProcess;
    return {};
}

std::optional<std::uint32_t> StartedProcess::exited() const
{
    DWORD code = 0;
    if (process_ == nullptr || WaitForSingleObject(process_, 0) != WAIT_OBJECT_0 ||
        GetExitCodeProcess(process_, &code) == 0) {
        return std::nullopt;
    }
    return code;
}

std::string run_elevated(const std::filesystem::path& program, const std::wstring& arguments,
                         void* window)
{
    // The shell runs verbs through COM on the calling thread.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const std::wstring folder = program.parent_path().wstring();
    SHELLEXECUTEINFOW run{};
    run.cbSize = sizeof run;
    run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    run.hwnd = static_cast<HWND>(window);
    run.lpVerb = L"runas";
    run.lpFile = program.c_str();
    run.lpParameters = arguments.c_str();
    run.lpDirectory = folder.c_str();
    run.nShow = SW_HIDE;

    std::string problem;
    if (ShellExecuteExW(&run) == 0) {
        const DWORD error = GetLastError();
        problem = error == ERROR_CANCELLED ? "The Windows prompt was declined"
                                           : windows_words(error);
    } else if (const Handle process(run.hProcess); process) {
        DWORD code = 1;
        if (WaitForSingleObject(process.get(), 30'000) != WAIT_OBJECT_0) {
            problem = "It is taking longer than expected";
        } else if (GetExitCodeProcess(process.get(), &code) == 0 || code != 0) {
            problem = "It ended with code " + std::to_string(code);
        }
    }
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    return problem;
}

void* active_window() { return GetActiveWindow(); }

// ---------------------------------------------------------------------------
// The sign-in entry
// ---------------------------------------------------------------------------

RunEntry read_run_entry(const std::wstring& name)
{
    RunEntry out;
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, name.c_str(), RRF_RT_REG_SZ, nullptr, nullptr,
                     &size) != ERROR_SUCCESS) {
        return out;
    }
    std::wstring text(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, name.c_str(), RRF_RT_REG_SZ, nullptr,
                     text.data(), &size) != ERROR_SUCCESS) {
        return out;
    }
    text.resize(size / sizeof(wchar_t));
    while (!text.empty() && text.back() == L'\0') {
        text.pop_back();
    }
    out.command = std::move(text);

    // Undocumented and stable since Windows 8: the first byte is odd for an
    // entry switched off in Task Manager or Settings.
    std::array<std::uint8_t, 64> approved{};
    size = static_cast<DWORD>(approved.size());
    out.turned_off = RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, name.c_str(),
                                  RRF_RT_REG_BINARY, nullptr, approved.data(),
                                  &size) == ERROR_SUCCESS &&
                     size > 0 && (approved[0] & 1U) != 0;
    return out;
}

bool write_run_entry(const std::wstring& name, const std::wstring& command)
{
    if (command.empty()) {
        const LSTATUS gone = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, name.c_str());
        return gone == ERROR_SUCCESS || gone == ERROR_FILE_NOT_FOUND;
    }
    return RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, name.c_str(), REG_SZ, command.c_str(),
                           static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) ==
           ERROR_SUCCESS;
}

}  // namespace revenant::ui
