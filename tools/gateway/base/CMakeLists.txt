# What the gateway stands on and no single part of it owns: the engine link and
# its launcher, the log and stop signal, the JSON reader and writer, the
# desktop's saved settings, the voice boost and the spectrum's columns.
#
# listen.cpp is compiled in directly rather than linking revenant_rpc_server,
# which would pull the whole engine (core, transcribe) into the gateway for the
# sake of one socket function.
add_library(revenant_gateway_base STATIC
    "${CMAKE_SOURCE_DIR}/core/rpc/listen.cpp"
    desktop_settings.cpp
    display_sync.cpp
    engine_link.cpp
    host.cpp
    protocol.cpp
    spectrum_reducer.cpp
    voice_gain.cpp
)

target_include_directories(revenant_gateway_base PUBLIC "${CMAKE_SOURCE_DIR}")
# The desktop's scale rules, ui/render's Qt-free headers, which include each
# other as "render/...". No Qt and no ui source file is compiled in.
target_include_directories(revenant_gateway_base PUBLIC "${CMAKE_SOURCE_DIR}/ui")

# revenant_rpc_client carries token.cpp, whose write_private_file is the one
# implementation of "readable by this account and SYSTEM only".
#
# OpenSSL arrives through capnproto[openssl] in vcpkg.json, not as its own
# dependency line.
target_link_libraries(revenant_gateway_base
    PUBLIC
        revenant_rpc_client
        revenant_launch
        OpenSSL::SSL
        OpenSSL::Crypto
        CapnProto::capnp-json
)

# Windows SDK import libraries: GetAdaptersAddresses, inet_pton, and the
# CryptoAPI calls the static OpenSSL build pulls in.
if(WIN32)
    target_link_libraries(revenant_gateway_base PUBLIC iphlpapi ws2_32 crypt32 ole32)
endif()

revenant_apply_warnings(revenant_gateway_base)
