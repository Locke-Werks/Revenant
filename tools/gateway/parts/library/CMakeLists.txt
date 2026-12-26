add_library(revenant_gateway_library STATIC
    capture.cpp
    desktop_store.cpp
    folders.cpp
    part.cpp
    recordings.cpp
)
target_link_libraries(revenant_gateway_library PUBLIC revenant_gateway_core)
if(WIN32)
    target_link_libraries(revenant_gateway_library PRIVATE advapi32 ole32 shell32)
endif()
target_include_directories(revenant_gateway_library PUBLIC "${CMAKE_SOURCE_DIR}/ui")
revenant_apply_warnings(revenant_gateway_library)
