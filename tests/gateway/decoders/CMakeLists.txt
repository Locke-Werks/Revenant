revenant_gateway_test(test_gateway_decoders cases.cpp test_decoders.cpp)
# The engine's own list of decoders, which the part's rules about them are held to.
target_link_libraries(test_gateway_decoders PRIVATE
    revenant_gateway_decoders gateway_test_support revenant_rpc_server)
