#include "stand_in_engine.h"

#include <cmath>
#include <future>
#include <thread>
#include <utility>

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/async.h>

#include "core/rpc/revenant.capnp.h"

namespace revenant::ui::test {
namespace {

namespace schema = revenant::rpc::schema;

// Bin zero is half a coarse channel below the bottom of the band:
// -rate * (M + 1) / (2M), relative to the source's centre.
constexpr std::int64_t kBinZeroNumerator = -kSourceRate * (std::int64_t{kChannels} + 1);
constexpr std::int64_t kBinZeroDenominator = 2 * std::int64_t{kChannels};
constexpr double kBinZeroHz =
    static_cast<double>(kBinZeroNumerator) / static_cast<double>(kBinZeroDenominator);

// Where the engine's own axis has a signal: a sampled band repeats every sample
// rate, so one past the engine's last bin is measured one rate lower.
[[nodiscard]] double engine_offset_hz(std::int64_t signal_hz)
{
    auto offset = static_cast<double>(signal_hz - kSourceCentre);
    if (offset >= kBinZeroHz + (kBins - 0.5) * kBinHz) {
        offset -= static_cast<double>(kSourceRate);
    }
    return offset;
}

void write_geometry(schema::SpectrumGeometry::Builder out)
{
    out.setTransform(kTransform);
    out.setBinsPerChannel(kTransform / 2);
    out.setChannels(kChannels);
    out.setBins(kBins);
    auto width = out.initBinWidth();
    width.setNumerator(kSourceRate);
    width.setDenominator(kBins);
    auto zero = out.initBinZero();
    zero.setNumerator(kBinZeroNumerator);
    zero.setDenominator(kBinZeroDenominator);
}

class SubscriptionStub final : public schema::SpectrumSubscription::Server {
    kj::Promise<void> cancel(CancelContext) override { return kj::READY_NOW; }
};

class SessionStub final : public schema::Session::Server, private kj::TaskSet::ErrorHandler {
public:
    SessionStub(std::int64_t signal_hz, Lists lists)
        : signal_hz_(signal_hz), lists_(lists), sends_(*this)
    {
    }

private:
    kj::Promise<void> info(InfoContext context) override
    {
        auto out = context.getResults().initInfo();
        auto grid = out.initGrid();
        grid.setChannels(kChannels);
        grid.setTapsPerBranch(17);
        grid.setDecimation(kChannels / 2);
        out.setSourceRate(static_cast<std::uint32_t>(kSourceRate));
        out.setChannelRate(static_cast<std::uint32_t>(2 * kSourceRate / kChannels));
        out.setChannelSpacing(kSourceRate / kChannels);
        out.setSourceCenter(kSourceCentre);
        out.setSourceEpoch(1);
        write_geometry(out.initSpectrum());
        return kj::READY_NOW;
    }

    kj::Promise<void> running(RunningContext context) override
    {
        context.getResults().setRunning(true);
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeSpectrum(SubscribeSpectrumContext context) override
    {
        auto receiver = context.getParams().getReceiver();
        context.getResults().setSubscription(kj::heap<SubscriptionStub>());

        auto request = receiver.frameRequest();
        auto frame = request.initFrame();
        auto power = frame.initPowerDb(kBins);
        for (std::uint32_t bin = 0; bin < kBins; ++bin) {
            power.set(bin, -100.0F);
        }
        const double at = (engine_offset_hz(signal_hz_) - kBinZeroHz) / kBinHz;
        power.set(static_cast<std::uint32_t>(std::lround(at)), -20.0F);
        write_geometry(frame.initGeometry());
        frame.setCount(16'384);
        frame.setSequence(1);
        frame.setFloorDb(-110.0F);
        frame.setCeilingDb(-10.0F);
        frame.setPercentileLowDb(-100.0F);
        frame.setPercentileHighDb(-100.0F);
        sends_.add(request.send().ignoreResult());
        return kj::READY_NOW;
    }

    // Up to v0.13.0 the detector had the frame's own frequency.
    kj::Promise<void> detections(DetectionsContext context) override
    {
        auto list = context.getResults().initDetections();
        auto one = list.initDetections(1)[0];
        one.setId(1);
        one.setCenterHz(lists_ == Lists::True
                            ? signal_hz_
                            : kSourceCentre + std::llround(engine_offset_hz(signal_hz_)));
        one.setBandwidthHz(2'000);
        one.setSnr2500Db(40.0);
        one.setConfidence(0.99);
        one.setMarginConfidence(0.99);
        one.setState(schema::TrackState::LIVE);
        list.setDecisions(1);
        list.setLastDecision(16'384);
        list.setTotal(1);
        list.setDetectionThresholdDb(6.0);
        return kj::READY_NOW;
    }

    void taskFailed(kj::Exception&&) override {}  // the link closed first

    std::int64_t signal_hz_;
    Lists lists_;
    kj::TaskSet sends_;
};

class AuthenticatorStub final : public schema::Authenticator::Server {
public:
    AuthenticatorStub(std::int64_t signal_hz, Lists lists) : signal_hz_(signal_hz), lists_(lists)
    {
    }

private:
    kj::Promise<void> login(LoginContext context) override
    {
        context.getResults().setSession(kj::heap<SessionStub>(signal_hz_, lists_));
        return kj::READY_NOW;
    }

    std::int64_t signal_hz_;
    Lists lists_;
};

}  // namespace

struct StandInEngine::Loop {
    kj::Own<const kj::Executor> executor;
    kj::Own<kj::PromiseFulfiller<void>> stop;  // the loop thread's own
    std::thread thread;
};

StandInEngine::StandInEngine(std::int64_t signal_hz, Lists lists)
    : loop_(std::make_unique<Loop>())
{
    std::promise<void> ready;
    loop_->thread = std::thread([this, signal_hz, lists, &ready] {
        auto io = kj::setupAsyncIo();
        auto stopping = kj::newPromiseAndFulfiller<void>();
        auto address =
            io.provider->getNetwork().parseAddress("127.0.0.1", 0).wait(io.waitScope);
        auto listener = address->listen();
        capnp::TwoPartyServer server(kj::heap<AuthenticatorStub>(signal_hz, lists));

        port_ = static_cast<std::uint16_t>(listener->getPort());
        loop_->executor = kj::getCurrentThreadExecutor().addRef();
        loop_->stop = kj::mv(stopping.fulfiller);
        ready.set_value();

        server.listen(*listener).exclusiveJoin(kj::mv(stopping.promise)).wait(io.waitScope);
    });
    ready.get_future().wait();
}

StandInEngine::~StandInEngine()
{
    loop_->executor->executeSync([this] {
        loop_->stop->fulfill();
        loop_->stop = nullptr;
    });
    loop_->thread.join();
}

rpc::Token StandInEngine::token()
{
    rpc::Token out{};
    out.fill(0x41);
    return out;
}

}  // namespace revenant::ui::test
