#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/controls/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published controls examples are accepted or refused as they say", "[gateway][controls]")
{
    fixtures::Cases cases;
    fixtures::add_controls(cases);
    fixtures::check_cases(cases, controls_operations());
}
