#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/library/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published library examples are accepted or refused as they say", "[gateway][library]")
{
    fixtures::Cases cases;
    fixtures::add_library(cases);
    fixtures::check_cases(cases, library_operations());
}
