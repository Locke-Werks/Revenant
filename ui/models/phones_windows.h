// The parts of the Phones and tablets page that are Windows and not Qt: the
// client end of the gateway's pipe, and starting, stopping and asking after
// the programs beside this one. models/phones_link.h is what uses them.
//
// WHO IS ON THE OTHER END. The gateway's pipe admits only its own account, and
// that protects the gateway. It does not protect this end: a pipe name is
// free for anyone on the machine to take before the gateway does, and whoever
// holds it could hand this page a pairing link of their own to show. So the
// server's process is looked up and has to run as the same user, and the pipe
// is opened so that the server may see who this is and not act as them.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "models/phones_state.h"

namespace revenant::ui {

// The pipe of this sign-in session's gateway.
[[nodiscard]] std::wstring gateway_pipe_name();

// A connection to the gateway for as long as this object lives, made again
// whenever it is lost. All of it happens on a thread of its own.
class PhonesPipe {
public:
    // Both are called on that thread. state is called when it changes, and no
    // line comes before the Connected it belongs to.
    struct Events {
        std::function<void(GatewayLink)> state;
        std::function<void(std::string)> line;
    };

    PhonesPipe(std::wstring name, Events events);

    // Closes the connection, which cancels a code it had out, and waits for
    // the thread. Neither event is called after this returns.
    ~PhonesPipe();
    PhonesPipe(const PhonesPipe&) = delete;
    PhonesPipe& operator=(const PhonesPipe&) = delete;

    // The newline is added here. Dropped when there is no connection.
    void send(std::string line);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Whether a named mutex exists in this sign-in session.
[[nodiscard]] bool mutex_exists(const std::wstring& name);

// Whether this process holds an administrator's token that User Account
// Control raised. False where there is nothing to raise.
[[nodiscard]] bool raised_by_uac();

// A process started from here and watched, not owned: it goes on without this
// one.
class StartedProcess {
public:
    ~StartedProcess();
    StartedProcess() = default;
    StartedProcess(const StartedProcess&) = delete;
    StartedProcess& operator=(const StartedProcess&) = delete;

    // With no console and no inherited handles. Returns why not, or empty.
    [[nodiscard]] std::string start(const std::filesystem::path& program,
                                    const std::wstring& arguments);

    // The exit code once it has ended.
    [[nodiscard]] std::optional<std::uint32_t> exited() const;

    [[nodiscard]] bool started() const { return process_ != nullptr; }
    void forget();

private:
    void* process_ = nullptr;
};

// Runs a program elevated, asking the operator through Windows, and waits for
// it. Blocks for as long as the prompt is up, so not for the GUI thread.
// Returns why it did not succeed, or empty.
[[nodiscard]] std::string run_elevated(const std::filesystem::path& program,
                                       const std::wstring& arguments, void* window);

// The window the elevation prompt belongs to. GUI thread only.
[[nodiscard]] void* active_window();

// The command under the sign-in Run key, and whether Windows' own Startup apps
// list has it turned off, which leaves the command there and does not run it.
struct RunEntry {
    std::wstring command;
    bool turned_off = false;
};
[[nodiscard]] RunEntry read_run_entry(const std::wstring& name);

// An empty command takes the entry away. False when Windows refused.
[[nodiscard]] bool write_run_entry(const std::wstring& name, const std::wstring& command);

}  // namespace revenant::ui
