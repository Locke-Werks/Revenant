# One library for each group of features, so that its tests link nothing else.
set(gateway_parts controls tuning speech decoders rds images bursts voice library replay memories plugins)
foreach(part IN LISTS gateway_parts)
    add_subdirectory(${part})
endforeach()

add_library(revenant_gateway_parts STATIC parts.cpp)
list(TRANSFORM gateway_parts PREPEND revenant_gateway_)
target_link_libraries(revenant_gateway_parts PUBLIC ${gateway_parts})
revenant_apply_warnings(revenant_gateway_parts)
