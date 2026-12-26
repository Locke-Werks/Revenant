# revenant-gateway: the engine's front for paired clients on the local network
# or ZeroTier. docs/gateway-protocol.md is what it speaks.
#
# Four libraries, so a test links only what it exercises:
#
#   revenant_gateway_core     frames, JSON, cryptography, pairing, devices
#   revenant_gateway_host     adapters, firewall, the local pipe
#   revenant_gateway_session  the lease, commands, spectrum rows and sound
#   revenant_gateway_server   TLS, connections, and the pieces joined
#
# No web server and no kj-tls: the TLS here is TLS 1.3 only with resumption off,
# which kj-tls has no switch for, so tls.cpp drives OpenSSL itself.

find_package(OpenSSL REQUIRED)
find_package(CapnProto CONFIG REQUIRED)
find_package(Opus CONFIG REQUIRED)

add_library(revenant_gateway_core STATIC
    commands.cpp
    crypto.cpp
    devices.cpp
    events.cpp
    frames.cpp
    opening.cpp
    out_queue.cpp
    wire.cpp
)
target_link_libraries(revenant_gateway_core PUBLIC revenant_webgate_shared)
revenant_apply_warnings(revenant_gateway_core)

add_library(revenant_gateway_host STATIC
    firewall.cpp
    local_admin.cpp
    networks.cpp
)
target_include_directories(revenant_gateway_host PUBLIC "${CMAKE_SOURCE_DIR}")
target_link_libraries(revenant_gateway_host PUBLIC iphlpapi ws2_32 ole32 oleaut32 advapi32)
revenant_apply_warnings(revenant_gateway_host)

# opening.cpp writes addresses with networks.h's ipv4_text.
target_link_libraries(revenant_gateway_core PUBLIC revenant_gateway_host)

add_library(revenant_gateway_tls STATIC tls.cpp)
target_link_libraries(revenant_gateway_tls PUBLIC revenant_gateway_core CapnProto::kj-async OpenSSL::SSL)
revenant_apply_warnings(revenant_gateway_tls)
