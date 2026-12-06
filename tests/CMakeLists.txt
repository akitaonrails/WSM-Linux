add_executable(wsm_core_tests wsm_core_tests.cpp)
target_link_libraries(wsm_core_tests PRIVATE
    wsm-core
    wsm-compositor
    wsm-services
    wsm-appman
)
add_test(NAME wsm_core_tests COMMAND wsm_core_tests)

add_executable(wsm_provision_recovery_checks provision_recovery_checks.cpp)
target_include_directories(wsm_provision_recovery_checks PRIVATE
    "${PROJECT_SOURCE_DIR}/src/wsm-runtime/include")
add_test(NAME wsm_partial_install_probe
    COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/check_partial_install.sh"
            "$<TARGET_FILE:wsm_provision_recovery_checks>")
