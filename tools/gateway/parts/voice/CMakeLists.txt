# dv_feed.cpp is the web gateway's, and what it decides must be decided the same
# way here.
add_library(revenant_gateway_voice STATIC
    aliases.cpp
    call_rows.cpp
    part.cpp
    rules.cpp
    "${CMAKE_SOURCE_DIR}/tools/webgate/dv_feed.cpp"
)
target_link_libraries(revenant_gateway_voice PUBLIC revenant_gateway_core)
target_include_directories(revenant_gateway_voice PUBLIC "${CMAKE_SOURCE_DIR}/ui")
revenant_apply_warnings(revenant_gateway_voice)
