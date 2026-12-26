#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/tuning/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published tuning examples are accepted or refused as they say", "[gateway][tuning]")
{
    fixtures::Cases cases;
    fixtures::add_tuning(cases);
    fixtures::check_cases(cases, tuning_operations());
}
