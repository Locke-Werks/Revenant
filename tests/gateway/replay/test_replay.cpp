#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/replay/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published replay examples are accepted or refused as they say", "[gateway][replay]")
{
    fixtures::Cases cases;
    fixtures::add_replay(cases);
    fixtures::check_cases(cases, replay_operations());
}
