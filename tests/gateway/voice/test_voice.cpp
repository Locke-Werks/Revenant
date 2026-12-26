#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/voice/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published voice examples are accepted or refused as they say", "[gateway][voice]")
{
    fixtures::Cases cases;
    fixtures::add_voice(cases);
    fixtures::check_cases(cases, voice_operations());
}
