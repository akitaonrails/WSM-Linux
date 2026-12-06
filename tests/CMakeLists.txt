add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)

add_executable(wsm_guest_activity_tests guest_activity_tests.cpp)
target_link_libraries(wsm_guest_activity_tests PRIVATE wsm-appman)
add_test(NAME wsm_guest_activity_tests COMMAND wsm_guest_activity_tests)

add_test(NAME wsm_core_tests COMMAND wsm_core_tests)
