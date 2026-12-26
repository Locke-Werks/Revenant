add_library(revenant_gateway_speech STATIC part.cpp transcripts.cpp)
target_link_libraries(revenant_gateway_speech PUBLIC revenant_gateway_core)
# The names of talkgroups are the voice part's, a message's fields the
# decoders part's.
target_link_libraries(revenant_gateway_speech PRIVATE revenant_gateway_voice
                                                      revenant_gateway_decoders)
target_include_directories(revenant_gateway_speech PUBLIC "${CMAKE_SOURCE_DIR}/ui")
revenant_apply_warnings(revenant_gateway_speech)
