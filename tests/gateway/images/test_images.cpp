#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/images/part.h"

using namespace revenant;
using namespace revenant::gateway;

TEST_CASE("The published images examples are accepted or refused as they say", "[gateway][images]")
{
    fixtures::Cases cases;
    fixtures::add_images(cases);
    fixtures::check_cases(cases, images_operations());
}
