#include "tests/gateway/support/fake_bench.h"

#include <format>
#include <stdexcept>
#include <utility>

#include "tests/gateway/support/cases.h"

namespace revenant::gateway::test {

FakeBench::FakeBench(Part& part) : source_now(fixtures::example_source()), part_(part)
{
    const auto nothing = [](std::string_view) { return std::optional<std::string>(); };
    readers.display = nothing;
    readers.audio = nothing;
    engine.engine_info.source_center = source_now.center_hz;
    engine.engine_info.source_rate = source_now.rate_hz;
    engine.engine_info.source_epoch = source_now.epoch;
}

std::uint32_t FakeBench::add(std::int64_t hz, rpc::Demod mode)
{
    rpc::VrxParams params;
    params.demod = mode;
    const auto opened = open(params, hz);
    if (!opened) {
        throw std::runtime_error(opened.error().message);
    }
    return opened->vrx;
}

void FakeBench::renumber(std::uint32_t vrx)
{
    const auto id = engine.add_vrx(held.at(vrx).params, rpc::VrxLifetime::Session);
    static_cast<void>(engine.remove_vrx(engine_ids.at(vrx)));
    engine_ids[vrx] = *id;
}

void FakeBench::remove(std::uint32_t vrx, std::string_view cause)
{
    static_cast<void>(engine.remove_vrx(engine_ids.at(vrx)));
    engine_ids.erase(vrx);
    held.erase(vrx);
    decoders.erase(vrx);
    passbands.erase(vrx);
    part_.receiver_gone(*this, vrx, cause);
}

Answer<Outcome> FakeBench::send(std::string_view op, std::string_view args)
{
    const auto parsed = parse_client_message(
        std::format(R"({{"id":{},"op":"{}","args":{}}})", next_command_++, op, args));
    if (!parsed) {
        throw std::runtime_error("not a message: " + std::string(args));
    }
    if (parsed->refusal) {
        return std::unexpected(*parsed->refusal);
    }
    const auto operations = part_.operations();
    const auto it = std::ranges::find(operations, op, &Operation::op);
    if (it == operations.end()) {
        return refuse(code::kUnknownOp, "no such operation");
    }
    if (auto wrong = check_all(parsed->command, it->arguments)) {
        return std::unexpected(std::move(*wrong));
    }
    if (it->check != nullptr) {
        if (auto wrong = it->check(parsed->command)) {
            return std::unexpected(std::move(*wrong));
        }
    }
    if (!it->slow) {
        return part_.run(parsed->command, *this);
    }
    auto job = part_.begin(parsed->command, *this);
    if (!job) {
        return std::unexpected(job.error());
    }
    auto done = job->work(engine);
    if (job->after) {
        return job->after(std::move(done), *this);
    }
    if (!done) {
        return std::unexpected(done.error());
    }
    return Outcome{.json = *done};
}

void FakeBench::run_later()
{
    while (!waiting_.empty()) {
        const auto task = std::move(waiting_.front());
        waiting_.pop_front();
        task();
    }
}

std::vector<Bench::Placed> FakeBench::all() const
{
    std::vector<Placed> out;
    for (const auto& [vrx, r] : held) {
        out.push_back({engine_ids.at(vrx), &r});
    }
    return out;
}

std::optional<Bench::Placed> FakeBench::receiver(std::uint32_t vrx) const
{
    const auto it = held.find(vrx);
    return it == held.end() ? std::nullopt
                            : std::optional(Placed{engine_ids.at(vrx), &it->second});
}

std::optional<std::uint32_t> FakeBench::vrx_of(std::uint64_t id) const
{
    for (const auto& [vrx, engine_id] : engine_ids) {
        if (engine_id == id) {
            return vrx;
        }
    }
    return std::nullopt;
}

Answer<Receiver> FakeBench::change(std::uint32_t vrx,
                                   const std::function<void(rpc::VrxParams&)>& edit)
{
    const auto it = held.find(vrx);
    if (it == held.end()) {
        return refuse(code::kGone, "That receiver is gone.");
    }
    rpc::VrxParams params = it->second.params;
    edit(params);
    if (const auto set = engine.set_vrx_params(engine_ids.at(vrx), params); !set) {
        return std::unexpected(engine_refusal(set.error()));
    }
    it->second.params = params;
    it->second.hz = source_now.center_hz + params.center;
    return it->second;
}

Answer<Receiver> FakeBench::open(rpc::VrxParams params, std::int64_t hz)
{
    params.center = hz - source_now.center_hz;
    const auto id = engine.add_vrx(params, rpc::VrxLifetime::Session);
    if (!id) {
        return std::unexpected(engine_refusal(id.error()));
    }
    Receiver r;
    r.vrx = next_vrx_++;
    r.n = r.vrx;
    r.hz = hz;
    r.params = params;
    held[r.vrx] = r;
    engine_ids[r.vrx] = *id;
    return r;
}

Status FakeBench::close(std::uint32_t vrx, std::string_view cause, std::string)
{
    if (!held.contains(vrx)) {
        return fail("That receiver is gone.");
    }
    closed.emplace_back(vrx, std::string(cause));
    remove(vrx, cause);
    return {};
}

void FakeBench::mark(std::uint32_t vrx, const std::function<void(Receiver&)>& edit)
{
    if (const auto it = held.find(vrx); it != held.end()) {
        edit(it->second);
    }
}

void FakeBench::refresh(std::uint32_t vrx)
{
    if (const auto it = held.find(vrx); it != held.end()) {
        if (const auto status = engine.vrx_status(engine_ids.at(vrx))) {
            it->second.params = status->params;
        }
    }
}

void FakeBench::remember(std::optional<bool> spur_on, std::optional<bool> loop_on)
{
    spur = spur_on ? spur_on : spur;
    loop = loop_on ? loop_on : loop;
}

void FakeBench::show_detections(double min_confidence, double min_margin)
{
    shown_confidence = min_confidence;
    shown_margin = min_margin;
}

void FakeBench::want_passband(std::string_view, std::uint32_t vrx, bool on)
{
    if (on) {
        passbands.insert(vrx);
    } else {
        passbands.erase(vrx);
    }
}

Status FakeBench::want_decoder(std::string_view, std::uint32_t vrx, const std::string& decoder,
                               bool on)
{
    if (!held.contains(vrx)) {
        return fail("That receiver is gone.");
    }
    if (!on) {
        if (decoders[vrx].erase(decoder) != 0) {
            engine.unsubscribe_decoded(engine_ids.at(vrx), decoder);
        }
        return {};
    }
    if (const auto granted =
            engine.subscribe_decoded(engine_ids.at(vrx), decoder, {}, {}, {});
        !granted) {
        return std::unexpected(granted.error());
    }
    decoders[vrx].insert(decoder);
    return {};
}

Bench::Feed FakeBench::wideband_feed(const std::string& decoder)
{
    return {[this](const rpc::DecodedMessage& m) { part_.decoded(*this, 0, m, fixtures::kNoonNs); },
            [this, decoder](const std::string& why) { part_.decoder_ended(*this, 0, decoder, why); },
            [this](const rpc::DecodedImageEvent& e) { part_.decoded_image(*this, 0, e); }};
}

std::vector<std::string> FakeBench::wanted_decoders(std::string_view, std::uint32_t vrx) const
{
    const auto it = decoders.find(vrx);
    return it == decoders.end() ? std::vector<std::string>()
                                : std::vector<std::string>(it->second.begin(), it->second.end());
}

void FakeBench::tell(std::string_view key, std::string event, std::optional<std::string> change)
{
    std::string& last = states[std::string(key)];
    if (last != event) {
        last = event;
        told.push_back({std::string(key), std::move(event), std::move(change)});
    }
}

Bench::Later FakeBench::later()
{
    return [this](std::function<void()> task) { waiting_.push_back(std::move(task)); };
}

std::optional<std::string> FakeBench::kept(std::string_view name) const
{
    const auto it = stored.find(std::string(name));
    return it == stored.end() ? std::nullopt : std::optional(it->second);
}

Status FakeBench::keep(std::string_view name, std::optional<std::string> json)
{
    if (json) {
        stored[std::string(name)] = std::move(*json);
    } else {
        stored.erase(std::string(name));
    }
    return {};
}

}  // namespace revenant::gateway::test
