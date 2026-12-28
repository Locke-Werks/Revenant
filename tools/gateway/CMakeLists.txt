# revenant-gateway: the engine's front for paired clients on the local network
# or ZeroTier. docs/gateway-protocol.md is what it speaks.
#
# Libraries, so a test links only what it exercises:
#
#   revenant_gateway_base     the engine link, the log and stop signal, JSON
#   revenant_gateway_core     frames, JSON, cryptography, pairing, devices
#   revenant_gateway_host     adapters, the networks that may connect, firewall,
#                             the local pipe, the upgrade's clearing away of the
#                             web page
#   revenant_gateway_session  the lease, commands, spectrum rows and sound
#   revenant_gateway_parts    the features behind the rest of the commands
#   revenant_gateway_server   TLS, connections, and the pieces joined
#
# No kj-tls: the TLS here is TLS 1.3 only with resumption off,
# which kj-tls has no switch for, so tls.cpp drives OpenSSL itself.

find_package(OpenSSL REQUIRED)
find_package(CapnProto CONFIG REQUIRED)
find_package(Opus CONFIG REQUIRED)

add_subdirectory(base)

add_library(revenant_gateway_core STATIC
    arguments.cpp
    commands.cpp
    crypto.cpp
    devices.cpp
    engine_words.cpp
    events.cpp
    frames.cpp
    opening.cpp
    out_queue.cpp
    settings.cpp
    wire.cpp
)
target_link_libraries(revenant_gateway_core PUBLIC revenant_gateway_base)
revenant_apply_warnings(revenant_gateway_core)

add_subdirectory(parts)

add_library(revenant_gateway_host STATIC
    firewall.cpp
    local_admin.cpp
    network_list.cpp
    networks.cpp
    web_gateway_removal.cpp
)
target_include_directories(revenant_gateway_host PUBLIC "${CMAKE_SOURCE_DIR}")
target_link_libraries(revenant_gateway_host PUBLIC iphlpapi ws2_32 ole32 oleaut32 advapi32 shell32 uuid)
revenant_apply_warnings(revenant_gateway_host)

# opening.cpp writes addresses with networks.h's ipv4_text.
target_link_libraries(revenant_gateway_core PUBLIC revenant_gateway_host)

add_library(revenant_gateway_tls STATIC tls.cpp)
target_link_libraries(revenant_gateway_tls PUBLIC revenant_gateway_core CapnProto::kj-async OpenSSL::SSL)
revenant_apply_warnings(revenant_gateway_tls)

# The mix is the desktop's own, compiled here from the same files. None of them
# includes Qt.
add_library(revenant_gateway_session STATIC
    hub.cpp
    pictures.cpp
    radio.cpp
    sound.cpp
    "${CMAKE_SOURCE_DIR}/ui/audio/audio_mix.cpp"
    "${CMAKE_SOURCE_DIR}/ui/audio/audio_ring.cpp"
    "${CMAKE_SOURCE_DIR}/ui/audio/resampler.cpp"
)
target_include_directories(revenant_gateway_session PUBLIC "${CMAKE_SOURCE_DIR}/ui")
target_link_libraries(revenant_gateway_session PUBLIC revenant_gateway_core Opus::opus)
revenant_apply_warnings(revenant_gateway_session)

add_library(revenant_gateway_server STATIC
    phones.cpp
    server.cpp
)
target_link_libraries(revenant_gateway_server PUBLIC
    revenant_gateway_parts revenant_gateway_session revenant_gateway_tls revenant_gateway_host)
revenant_apply_warnings(revenant_gateway_server)

# A Windows program and not a console one, so that starting it at sign-in opens
# no window. It keeps its plain main().
add_executable(revenant-gateway WIN32 main.cpp)
target_link_libraries(revenant-gateway PRIVATE revenant_gateway_server)
target_compile_definitions(revenant-gateway PRIVATE
    REVENANT_GATEWAY_VERSION="${REVENANT_VERSION}")
if(MSVC)
    target_link_options(revenant-gateway PRIVATE /ENTRY:mainCRTStartup)
endif()
revenant_apply_warnings(revenant-gateway)
revenant_embed_version(revenant-gateway DESCRIPTION "Revenant gateway for paired devices")
