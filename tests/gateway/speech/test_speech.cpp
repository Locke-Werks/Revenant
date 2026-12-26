#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/speech/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published speech examples are accepted or refused as they say", "[gateway][speech]")
{
    fixtures::Cases cases;
    fixtures::add_speech(cases);
    fixtures::check_cases(cases, speech_operations());
}
