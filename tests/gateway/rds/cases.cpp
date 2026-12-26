#include "tests/gateway/support/cases.h"

#include <string_view>

#include "tools/gateway/parts/rds/part.h"

namespace revenant::gateway::fixtures {

namespace {

[[nodiscard]] std::vector<std::uint8_t> bytes(std::string_view text)
{
    return {text.begin(), text.end()};
}

[[nodiscard]] rpc::RdsStation locked()
{
    rpc::RdsStation s;
    s.region = rpc::RdsRegion::Rbds;
    s.health.lock = rpc::RdsLock::Locked;
    s.health.sync = rpc::RdsSync::Synced;
    s.health.quality = 0.942;
    s.health.blocks_good = 4180;
    s.health.blocks_corrected = 37;
    s.health.blocks_dropped = 12;
    return s;
}

[[nodiscard]] rpc::RdsStation full()
{
    rpc::RdsStation s = locked();
    s.pi = 0x1234;
    s.pi_valid = true;
    s.call_sign = "KAAA";
    s.pty = 6;
    s.pty_valid = true;
    s.pty_long_name = "Classic Rock";
    s.tp = true;
    s.tp_valid = true;
    s.ta_valid = true;
    s.music = true;
    s.music_valid = true;
    s.ps = bytes("EXAMPLE ");
    s.ps_received = 0xF;
    s.rt = bytes("A song by a band");
    s.rt_length = 16;
    s.rt_received = 0xF;
    s.ptyn = bytes("Oldies  ");
    s.ptyn_received = 3;
    s.ptyn_corrected = 2;
    s.clock = {.year = 2026, .month = 1, .day = 1, .hour = 12, .offset_half_hours = -12,
               .valid = true};
    s.af = {99'500'000, 101'100'000};
    s.af_announced = 3;
    s.oda = {{.group_type = 8, .aid = 0xCD46}};
    rpc::RdsEonEntry other;
    other.pi = 0x1235;
    other.ps = bytes("SECOND  ");
    other.ps_received = 0xF;
    other.tp = true;
    other.pty = 1;
    other.pty_valid = true;
    other.af = {102'300'000};
    other.ta_valid = true;
    rpc::RdsEonEntry unnamed;  // named so far by its PI alone
    unnamed.pi = 0x1236;
    s.eon = {other, unnamed};
    s.tmc.announced = true;
    s.tmc.aid = 0xCD46;
    s.tmc.group_type = 8;
    s.tmc.groups = 5;
    s.tmc.messages = {{.x = 0x1F, .y = 0x1234, .z = 0x5678, .receptions = 4},
                      {.x = 1, .y = 2, .z = 3, .receptions = 1}};
    s.ews = {.groups = 1, .group_type = 9, .block2_low = 1, .block3 = 0x00AB, .block3_valid = true};
    return s;
}

}  // namespace

void add_rds(Cases& cases)
{
    cases.valid("setRdsRegion", R"({"vrx":3,"region":"rbds"})",
                rds_region_reply(3, rpc::RdsRegion::Rbds));
    cases.invalid("setRdsRegion of no region", "setRdsRegion", R"({"vrx":3})");
    cases.invalid("setRdsRegion of an unknown region", "setRdsRegion",
                  R"({"vrx":3,"region":"us"})");
    cases.invalid("setRdsRegion of no receiver", "setRdsRegion", R"({"region":"rds"})");

    cases.event("rds", rds_event(3, full()));

    rpc::RdsStation half = locked();
    half.ps = bytes("EXAMPLE ");
    half.ps_received = 1;
    cases.event("rds of a station just tuned", rds_event(3, half));

    rpc::RdsStation none;
    none.region = rpc::RdsRegion::Rbds;
    cases.event("rds refused", rds_event(3, none, "The receiver is too narrow for RDS."));
}

}  // namespace revenant::gateway::fixtures
