// One part on a bench of its own: a scripted engine, receivers that are entries
// in a list, and everything the part said, for a test to read. Everything runs
// on the test's thread, a job's work included.

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "tests/gateway/support/fake_client.h"
#include "tools/gateway/part.h"

namespace revenant::gateway::test {

class FakeBench final : public Bench {
public:
    // With a radio open at 100 MHz, 2.4 MHz wide, and no receiver.
    explicit FakeBench(Part& part);

    FakeClient engine;
    bool connected = true;
    SourceState source_now;
    DesktopReaders readers;
    std::map<std::uint32_t, Receiver> held;
    std::map<std::uint32_t, std::uint64_t> engine_ids;
    std::map<std::string, std::string> stored;

    // ---- What the part said, oldest first
    struct Told {
        std::string key;
        std::string whole;
        std::optional<std::string> change;
    };
    std::vector<Told> told;                        // only when it differs from the last
    std::map<std::string, std::string> states;     // the last of each key
    std::vector<std::string> said;
    std::vector<ImageRows> images;
    std::size_t image_bytes_waiting = 0;
    std::vector<rpc::Transcript> passed;
    std::vector<std::pair<std::uint32_t, std::string>> closed;  // vrx and cause
    std::set<std::uint32_t> passbands;
    std::map<std::uint32_t, std::set<std::string>> decoders;
    double shown_confidence = 0.0;
    double shown_margin = 0.0;
    std::optional<bool> spur;
    std::optional<bool> loop;
    int source_refreshes = 0;

    // ---- What a test does
    // A receiver of the client's, as addVrx makes one. Its vrx.
    std::uint32_t add(std::int64_t hz, rpc::Demod mode);
    // Another engine number for the receiver, as a change of its mode gives.
    void renumber(std::uint32_t vrx);
    // Removes it, and tells the part.
    void remove(std::uint32_t vrx, std::string_view cause = "client");
    // One message from the client: the check, then run() or the whole job.
    Answer<Outcome> send(std::string_view op, std::string_view args = "{}");
    // What later() was given and has not run.
    void run_later();

    // ---- Bench
    rpc::Client* client() override { return connected ? &engine : nullptr; }
    const SourceState& radio() const override { return source_now; }
    std::vector<Placed> all() const override;
    std::optional<Placed> receiver(std::uint32_t vrx) const override;
    std::optional<std::uint32_t> vrx_of(std::uint64_t id) const override;
    Answer<Receiver> change(std::uint32_t vrx,
                            const std::function<void(rpc::VrxParams&)>& edit) override;
    Answer<Receiver> open(rpc::VrxParams params, std::int64_t hz) override;
    Status close(std::uint32_t vrx, std::string_view cause, std::string reason) override;
    void mark(std::uint32_t vrx, const std::function<void(Receiver&)>& edit) override;
    void refresh(std::uint32_t vrx) override;
    void refresh_source() override { ++source_refreshes; }
    void remember(std::optional<bool> spur_on, std::optional<bool> loop_on) override;
    void show_detections(double min_confidence, double min_margin) override;
    void want_passband(std::string_view who, std::uint32_t vrx, bool on) override;
    Status want_decoder(std::string_view who, std::uint32_t vrx, const std::string& decoder,
                        bool on) override;
    Feed wideband_feed(const std::string& decoder) override;
    void pass_transcript(const rpc::Transcript& transcript) override
    {
        passed.push_back(transcript);
    }
    std::vector<std::string> wanted_decoders(std::string_view who,
                                             std::uint32_t vrx) const override;
    void tell(std::string_view key, std::string event, std::optional<std::string> change) override;
    void untell(std::string_view key) override { states.erase(std::string(key)); }
    void say(std::string event) override { said.push_back(std::move(event)); }
    void image(ImageRows rows) override { images.push_back(std::move(rows)); }
    std::size_t images_waiting() const override { return image_bytes_waiting; }
    Later later() override;
    std::optional<std::string> kept(std::string_view name) const override;
    Status keep(std::string_view name, std::optional<std::string> json) override;
    const DesktopReaders& desktop() const override { return readers; }

private:
    Part& part_;
    std::uint32_t next_vrx_ = 1;
    std::uint64_t next_command_ = 1;
    std::deque<std::function<void()>> waiting_;
};

}  // namespace revenant::gateway::test
