#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/rds/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published rds examples are accepted or refused as they say", "[gateway][rds]")
{
    fixtures::Cases cases;
    fixtures::add_rds(cases);
    fixtures::check_cases(cases, rds_operations());
}
