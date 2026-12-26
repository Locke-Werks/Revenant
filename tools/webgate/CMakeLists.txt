# The web gateway: an HTTPS and WebSocket front for the engine's Cap'n Proto
# session, so a phone on the LAN can drive the radio.
#
# The units live in libraries so tests/webgate can link them without the
# executable.
#
# OpenSSL arrives through capnproto[openssl] in vcpkg.json (kj-tls links it),
# not as its own dependency line, so the version used for certificates is the
# one the TLS listener will use.

find_package(OpenSSL REQUIRED)
find_package(CapnProto CONFIG REQUIRED)
find_package(Opus CONFIG REQUIRED)

# What revenant-gateway (tools/gateway) uses as well: the engine link and
# launcher, the log and stop signal, the JSON reader and writer, the desktop's
# saved settings, the voice boost and the sample rate conversion. A library of
# its own so that gateway links these without the HTTP server or the Media
# Foundation encoder, which it has no use for.
#
# listen.cpp is compiled in directly rather than linking revenant_rpc_server,
# which would pull the whole engine (core, transcribe) into a web gateway for
# the sake of one socket function.
add_library(revenant_webgate_shared STATIC
    "${CMAKE_SOURCE_DIR}/core/rpc/listen.cpp"
    engine_link.cpp
    spectrum_reducer.cpp
    display_sync.cpp
    voice_gain.cpp
    desktop_settings.cpp
    protocol.cpp
    host.cpp
)

target_include_directories(revenant_webgate_shared PUBLIC "${CMAKE_SOURCE_DIR}")
# The desktop's scale rules, ui/render's Qt-free headers, which include each
# other as "render/...". No Qt and no ui source file is compiled in.
target_include_directories(revenant_webgate_shared PUBLIC "${CMAKE_SOURCE_DIR}/ui")

# revenant_rpc_client carries token.cpp, whose write_private_file is the one
# implementation of "readable by this account and SYSTEM only".
target_link_libraries(revenant_webgate_shared
    PUBLIC
        revenant_rpc_client
        revenant_launch
        OpenSSL::SSL
        OpenSSL::Crypto
        Opus::opus
        CapnProto::capnp-json
)

# Windows SDK import libraries: GetAdaptersAddresses, inet_pton, and the
# CryptoAPI calls the static OpenSSL build pulls in.
if(WIN32)
    target_link_libraries(revenant_webgate_shared PUBLIC iphlpapi ws2_32 crypt32 ole32)
endif()

revenant_apply_warnings(revenant_webgate_shared)

add_library(revenant_webgate_lib STATIC
    certs.cpp
    static_files.cpp
    audio_hls.cpp
    hls_playlist.cpp
    http.cpp
    audio_opus.cpp
    session.cpp
    dispatch.cpp
    dv_feed.cpp
    phone_streams.cpp
    phone_hub.cpp
    gateway.cpp
)

target_link_libraries(revenant_webgate_lib
    PUBLIC
        revenant_webgate_shared
        CapnProto::kj-http
        CapnProto::kj-tls
)

if(WIN32)
    # mfplat/mfuuid/wmcodecdspuuid: the AAC encoder MFT used by the HLS path.
    target_link_libraries(revenant_webgate_lib PUBLIC mfplat mfuuid wmcodecdspuuid)
    # MFPlat.dll is the one Media Foundation DLL imported (mfuuid and
    # wmcodecdspuuid are GUIDs, linked statically). Windows N has no Media
    # Foundation, and a load-time import would stop the gateway, and with it
    # the installer's --stop hook, from starting at all. Delay-loaded, it is
    # loaded only when the HLS path first makes an encoder, after
    # media_foundation_present() has checked (audio_hls.h).
    if(MSVC)
        target_link_libraries(revenant_webgate_lib PUBLIC delayimp)
        target_link_options(revenant_webgate_lib PUBLIC /DELAYLOAD:MFPlat.dll)
    endif()
endif()

revenant_apply_warnings(revenant_webgate_lib)

# WIN32: a Windows-subsystem program, so the HKLM Run entry that starts it at
# sign-in opens no console window. main() stays the entry point, and host.h
# attaches to a terminal's console when started from one.
add_executable(revenant-webgate WIN32 main.cpp)
target_link_libraries(revenant-webgate PRIVATE revenant_webgate_lib)
if(MSVC)
    target_link_options(revenant-webgate PRIVATE /ENTRY:mainCRTStartup)
endif()

revenant_apply_warnings(revenant-webgate)
revenant_embed_version(revenant-webgate DESCRIPTION "Revenant web gateway")

# The phone web app. Needs Node at configure time; without it the target is
# skipped so a machine that only builds the C++ (CI without Node) still
# configures. The gateway then runs without a web directory and serves 404s.
#
# Three steps keyed on different inputs, so an ordinary build repeats none of
# the expensive ones: npm ci reruns when the lockfile changes, the bundle when a
# source changes, and the copy beside the exe on every build of the target.
#
# The bundle goes to one directory per build tree, shared by the configurations
# of a multi-config generator, and its output file is the custom command's
# OUTPUT, so deleting it also reruns the bundle. The copy is deliberately not
# stamped: a stamp is shared across configurations, and a Release build after a
# Debug one would find it current and never populate the Release exe's web/.
find_program(REVENANT_NPM npm)
find_program(REVENANT_NODE node)
if(REVENANT_NPM AND REVENANT_NODE)
    set(WEB_DIR "${CMAKE_SOURCE_DIR}/web")
    set(WEB_OUT "${CMAKE_CURRENT_BINARY_DIR}/web-dist")
    file(GLOB_RECURSE WEB_SOURCES CONFIGURE_DEPENDS
        "${WEB_DIR}/src/*" "${WEB_DIR}/static/*")
    if(WIN32)
        set(WEB_NPM_RUN cmd /c "${REVENANT_NPM}")
    else()
        set(WEB_NPM_RUN "${REVENANT_NPM}")
    endif()
    set(WEB_DEPS_STAMP "${CMAKE_CURRENT_BINARY_DIR}/web-npm-ci.stamp")

    add_custom_command(
        OUTPUT "${WEB_DEPS_STAMP}"
        # npm is npm.cmd on Windows. In the batch file the Visual Studio generator
        # writes, calling a .cmd without `call` ends the script, so the touch
        # below would never run; cmd /c is an executable and returns.
        COMMAND ${WEB_NPM_RUN} ci
        COMMAND "${CMAKE_COMMAND}" -E touch "${WEB_DEPS_STAMP}"
        DEPENDS "${WEB_DIR}/package.json" "${WEB_DIR}/package-lock.json"
        WORKING_DIRECTORY "${WEB_DIR}"
        COMMENT "web: npm ci"
        VERBATIM)

    # sw.js is the last file build.mjs writes, so it stands for the whole
    # directory.
    add_custom_command(
        OUTPUT "${WEB_OUT}/sw.js"
        COMMAND "${REVENANT_NODE}" build.mjs "${WEB_OUT}"
        DEPENDS "${WEB_DEPS_STAMP}" ${WEB_SOURCES}
                "${WEB_DIR}/build.mjs" "${WEB_DIR}/tsconfig.json"
        WORKING_DIRECTORY "${WEB_DIR}"
        COMMENT "web: bundle"
        VERBATIM)

    add_custom_target(revenant_web ALL
        DEPENDS "${WEB_OUT}/sw.js"
        COMMAND "${CMAKE_COMMAND}" -E remove_directory "$<TARGET_FILE_DIR:revenant-webgate>/web"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${WEB_OUT}"
                "$<TARGET_FILE_DIR:revenant-webgate>/web"
        COMMENT "web: copy beside revenant-webgate"
        VERBATIM)
else()
    message(STATUS "npm or node not found: skipping the revenant_web target (phone web app not built)")
endif()
