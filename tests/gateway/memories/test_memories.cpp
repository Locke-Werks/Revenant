#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/memories/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published memories examples are accepted or refused as they say", "[gateway][memories]")
{
    fixtures::Cases cases;
    fixtures::add_memories(cases);
    fixtures::check_cases(cases, memories_operations());
}
