# tools/gateway/base. The engine link's cases run a real engine in this process
# on a synthetic source, so they need a GPU and take the shared fixture for it.
revenant_gateway_test(test_gateway_base
    ../../reference/gpu_fixture.cpp
    test_cold_start.cpp
    test_desktop_settings.cpp
    test_display_sync.cpp
    test_dv_feed.cpp
    test_engine_link.cpp
    test_protocol.cpp
    test_spectrum_reducer.cpp
    test_voice_gain.cpp
)
target_link_libraries(test_gateway_base PRIVATE
    revenant_gateway_voice revenant_gateway_core revenant_rpc_fixture)
