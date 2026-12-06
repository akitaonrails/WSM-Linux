add_executable(wsm_core_tests wsm_core_tests.cpp)
add_executable(wsm_qemu_log_tail_tests qemu_log_tail_tests.cpp)
target_link_libraries(wsm_qemu_log_tail_tests PRIVATE wsm-core)
add_test(NAME wsm_qemu_log_tail_tests COMMAND wsm_qemu_log_tail_tests)

target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)
