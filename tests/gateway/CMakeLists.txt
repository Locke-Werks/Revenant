# revenant-gateway's tests. None of them opens a radio, changes the firewall or
# touches %LOCALAPPDATA%\Revenant: each has its own folder, pipe name and port.

find_package(OpenSSL REQUIRED)
find_package(Opus CONFIG REQUIRED)

function(revenant_gateway_test name)
    add_executable(${name} "${CMAKE_SOURCE_DIR}/tests/support/no_modal_dialogs.cpp" ${ARGN})
    target_link_libraries(${name} PRIVATE Catch2::Catch2WithMain)
    target_include_directories(${name} PRIVATE "${CMAKE_SOURCE_DIR}")
    target_compile_definitions(${name} PRIVATE REVENANT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    revenant_apply_warnings(${name})
    # Plain discovery and no resource lock: nothing here opens the dongle.
    catch_discover_tests(${name} PROPERTIES LABELS "gateway" TIMEOUT 300)
endfunction()

# A scripted engine and bench for the parts, and the examples each publishes.
add_library(gateway_test_support STATIC support/cases.cpp support/fake_bench.cpp)
target_link_libraries(gateway_test_support PUBLIC revenant_gateway_core Catch2::Catch2)
target_include_directories(gateway_test_support PUBLIC "${CMAKE_SOURCE_DIR}")
revenant_apply_warnings(gateway_test_support)

foreach(part controls tuning speech decoders rds images bursts voice library replay memories plugins)
    add_subdirectory(${part})
    list(APPEND gateway_part_cases ${part}/cases.cpp)
endforeach()

add_subdirectory(base)

# Frames, JSON, cryptography, pairing, devices, and the published fixtures.
revenant_gateway_test(test_gateway_core
    ${gateway_part_cases}
    fixtures.cpp
    test_crypto.cpp
    test_devices.cpp
    test_frames.cpp
    test_opening.cpp
    test_out_queue.cpp
    test_settings.cpp
    test_wire.cpp
)
target_link_libraries(test_gateway_core PRIVATE revenant_gateway_parts gateway_test_support)

# Adapters and peers, the firewall rules on a fake, the local pipe, and what an
# upgrade clears away.
revenant_gateway_test(test_gateway_host
    test_firewall.cpp
    test_local_admin.cpp
    test_network_list.cpp
    test_networks.cpp
    test_web_gateway_removal.cpp
)
target_link_libraries(test_gateway_host PRIVATE revenant_gateway_host)

# A paired client on Winsock and OpenSSL, for the tests that need the other end.
add_library(gateway_test_client STATIC client/test_client.cpp)
target_link_libraries(gateway_test_client PUBLIC
    revenant_gateway_core OpenSSL::SSL Opus::opus ws2_32)
revenant_apply_warnings(gateway_test_client)

revenant_gateway_test(test_gateway_tls test_tls.cpp)
target_link_libraries(test_gateway_tls PRIVATE revenant_gateway_tls gateway_test_client)

# Rows of the spectrum, and the mix with its Opus packets.
revenant_gateway_test(test_gateway_media test_pictures.cpp test_sound.cpp)
target_link_libraries(test_gateway_media PRIVATE revenant_gateway_session gateway_test_client)

# What the hub and the radio do for a part, on a scripted engine.
revenant_gateway_test(test_gateway_parts test_parts.cpp)
target_link_libraries(test_gateway_parts PRIVATE
    revenant_gateway_session revenant_gateway_bursts gateway_test_support)

# A real gateway in front of a real engine on a synthetic source. No case may ask
# for listSources: the engine opens every RTL-SDR it finds to describe it.
revenant_gateway_test(test_gateway_session test_session.cpp)
target_link_libraries(test_gateway_session PRIVATE
    revenant_gateway_session gateway_test_client)
target_compile_definitions(test_gateway_session PRIVATE
    REVENANT_ENGINE_EXE="$<TARGET_FILE:revenant-engine>"
    REVENANT_GATEWAY_EXE="$<TARGET_FILE:revenant-gateway>")
add_dependencies(test_gateway_session revenant-engine revenant-gateway)
