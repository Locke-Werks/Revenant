#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/decoders/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published decoders examples are accepted or refused as they say", "[gateway][decoders]")
{
    fixtures::Cases cases;
    fixtures::add_decoders(cases);
    fixtures::check_cases(cases, decoders_operations());
}
