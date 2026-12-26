#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/bursts/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published bursts examples are accepted or refused as they say", "[gateway][bursts]")
{
    fixtures::Cases cases;
    fixtures::add_bursts(cases);
    fixtures::check_cases(cases, bursts_operations());
}
