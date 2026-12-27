# The one test that runs the client's real EngineLink. revenant_ui_tests links no
# Qt on purpose, so this is a target of its own. It opens no window, no audio
# device, no radio and no GPU: the engine is a stand-in inside the test.
#
# Included rather than added as a subdirectory, because the generated schema is
# known as generated only in the directory that generates it.

# Every model, so a new one needs no edit here.
file(GLOB revenant_engine_axis_client CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/audio/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/audio/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/models/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/models/*.h")

add_executable(revenant_ui_engine_axis_tests
    "${REVENANT_SOURCE_DIR}/tests/support/no_modal_dialogs.cpp"
    tests/engine_axis/stand_in_engine.cpp
    tests/engine_axis/stand_in_engine.h
    tests/engine_axis/test_engine_axis.cpp
    ${revenant_engine_axis_client}
    ${revenant_capnp_sources}
    ${revenant_rpc_client_sources}
    "${REVENANT_SOURCE_DIR}/core/dsp/carrier_tracker.cpp"
)
set_target_properties(revenant_ui_engine_axis_tests PROPERTIES AUTOMOC ON)

# Two targets compile the generated schema, and only one may generate it.
add_custom_target(revenant_ui_schema
    DEPENDS ${revenant_capnp_sources} ${revenant_capnp_headers})
add_dependencies(revenant_ui revenant_ui_schema)
add_dependencies(revenant_ui_engine_axis_tests revenant_ui_schema)

target_include_directories(revenant_ui_engine_axis_tests PRIVATE
    "${REVENANT_SOURCE_DIR}"
    "${CAPNPC_OUTPUT_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/engine_axis"
)

target_link_libraries(revenant_ui_engine_axis_tests PRIVATE
    Catch2::Catch2
    Qt6::Core
    Qt6::Gui
    Qt6::Multimedia
    Qt6::Quick
    revenant_launch
    CapnProto::capnp-rpc
    CapnProto::capnp
    CapnProto::kj-async
    CapnProto::kj
    bcrypt
    shell32
    ole32
    advapi32
    ws2_32
)

revenant_apply_warnings(revenant_ui_engine_axis_tests)

# One ctest case, not discovery: listing the cases runs the binary during the
# build, before Qt's DLLs can be found.
add_test(NAME ui_engine_axis COMMAND revenant_ui_engine_axis_tests)
set_tests_properties(ui_engine_axis PROPERTIES
    LABELS "ui"
    TIMEOUT 120
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>"
)
