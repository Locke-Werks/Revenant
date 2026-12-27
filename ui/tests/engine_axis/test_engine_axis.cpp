// Where the desktop draws a signal, through the client's real path: an engine's
// frame arrives over the RPC, EngineLink takes it, and the spectrum's own
// mapping from a bin to a frequency is read back.
//
// The engine's bins begin half a coarse channel below the band. What it
// measures there is the band's top half channel, one sample rate lower, so a
// client that draws the bins as they come shows those signals at the wrong end.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <string>
#include <thread>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>

#include "models/engine_link.h"
#include "stand_in_engine.h"

using namespace revenant::ui;
using namespace revenant::ui::test;
using Catch::Approx;

namespace {

constexpr double kBandLow = static_cast<double>(kSourceCentre - kSourceRate / 2);
constexpr double kBandHigh = static_cast<double>(kSourceCentre + kSourceRate / 2);

template <typename Done>
[[nodiscard]] bool wait_until(Done done)
{
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done()) {
        if (std::chrono::steady_clock::now() > give_up) {
            return false;
        }
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

}  // namespace

TEST_CASE("a signal is drawn, clicked and boxed at the frequency it is received at",
          "[engine_axis]")
{
    // The last three are in the top half channel, 75 kHz wide.
    const std::int64_t offset =
        GENERATE(-1'190'000, 100'000, 1'100'000, 1'130'000, 1'140'000, 1'190'000);
    const Lists lists = GENERATE(Lists::OneRateLow, Lists::True);
    const std::int64_t signal_hz = kSourceCentre + offset;
    INFO("detections listed " << (lists == Lists::True ? "true" : "one sample rate low"));
    INFO("signal at " << signal_hz << " Hz, " << offset << " Hz from the centre");

    const StandInEngine engine(signal_hz, lists);
    EngineLink link;
    link.start(QStringLiteral("127.0.0.1"), engine.port(), 1);
    const bool arrived =
        wait_until([&] { return !link.frame().power_db.empty() && !link.detections().empty(); });
    INFO("the link says: " << link.errorText().toStdString());
    REQUIRE(arrived);
    REQUIRE_FALSE(link.viewZoomed());

    // Across the display, the way SpectrumItem places its peak marker.
    const auto& bins = link.frame().power_db;
    REQUIRE(bins.size() == kBins);
    const auto peak = std::distance(bins.begin(), std::ranges::max_element(bins));
    const double fraction = (static_cast<double>(peak) + 0.5) / static_cast<double>(bins.size());

    // A click there tunes to what the axis reads there.
    const double drawn_hz = link.viewFrequencyAtFraction(fraction);
    CHECK(drawn_hz == Approx(static_cast<double>(signal_hz)).margin(kBinHz));

    REQUIRE(link.detections().size() == 1);
    CHECK(static_cast<double>(link.detections().front().center_hz) ==
          Approx(static_cast<double>(signal_hz)).margin(kBinHz));
}

TEST_CASE("the widest view is the band the source samples", "[engine_axis]")
{
    const StandInEngine engine(kSourceCentre);
    EngineLink link;
    link.start(QStringLiteral("127.0.0.1"), engine.port(), 1);
    REQUIRE(wait_until([&] { return !link.frame().power_db.empty(); }));

    CHECK(link.spanLowHz() == Approx(kBandLow).margin(kBinHz));
    CHECK(link.spanHighHz() == Approx(kBandHigh).margin(kBinHz));
}

int main(int argc, char** argv)
{
    // EngineLink reads and writes the client's settings and its engine's token.
    // Neither may be the ones the user's own client has.
    const QTemporaryDir settings;
    if (!settings.isValid()) {
        return 2;
    }
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    QCoreApplication::setOrganizationName(QStringLiteral("Revenant tests"));
    QCoreApplication::setApplicationName(QStringLiteral("engine_axis"));
    qputenv("REVENANT_RPC_TOKEN",
            QByteArray::fromStdString(revenant::rpc::token_to_hex(StandInEngine::token())));

    QCoreApplication app(argc, argv);
    return Catch::Session().run(argc, argv);
}
