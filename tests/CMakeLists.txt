add_executable(wsm_provision_space_tests provision_space_tests.cpp)
target_link_libraries(wsm_provision_space_tests PRIVATE wsm-appman)
add_test(NAME wsm_provision_space_tests COMMAND wsm_provision_space_tests)

add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)
