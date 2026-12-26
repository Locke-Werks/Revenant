#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/plugins/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published plugins examples are accepted or refused as they say", "[gateway][plugins]")
{
    fixtures::Cases cases;
    fixtures::add_plugins(cases);
    fixtures::check_cases(cases, plugins_operations());
}
