# The file, its lock and its format are the desktop's own code, which holds no Qt.
add_library(revenant_gateway_memories STATIC
    changes.cpp
    part.cpp
    wire.cpp
    "${CMAKE_SOURCE_DIR}/ui/models/memory_file.cpp"
)
target_link_libraries(revenant_gateway_memories PUBLIC revenant_gateway_core shell32 ole32)
target_include_directories(revenant_gateway_memories PUBLIC "${CMAKE_SOURCE_DIR}/ui")
revenant_apply_warnings(revenant_gateway_memories)
