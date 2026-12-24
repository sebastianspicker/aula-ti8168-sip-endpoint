# Unit tests. Cross execution requires the explicit emulator opt-in. Each test
# is a standalone C program linked against the
# core library with the project's warning policy; a non-zero exit fails it.
# This is an explicit inventory, not a glob, like the core source list.
set(AULA_SIPD_TESTS
    test_control_frame
    test_control_protocol
    test_config_diagnostics
    test_config_parse
    test_request_decode
    test_sdp
    test_pjsip_options
    test_media_rx
    test_media_session
    test_endpoint
    test_rtsp_reorder
    test_rtsp_client
    test_sdp_reinvite
    test_parser_fuzz)
# These need the optional libraries; `make sipd-media-test` provides them.
if(AULA_SIPD_ENABLE_SRTP)
  list(APPEND AULA_SIPD_TESTS test_srtp)
endif()
if(AULA_SIPD_ENABLE_FAAD2)
  list(APPEND AULA_SIPD_TESTS test_native_audio)
endif()

foreach(_aula_test IN LISTS AULA_SIPD_TESTS)
  add_executable(${_aula_test} ${_aula_test}.c)
  target_include_directories(${_aula_test} PRIVATE "${PROJECT_SOURCE_DIR}/src"
                                                   "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(${_aula_test} PRIVATE aula_sipd_core)
  aula_sipd_apply_platform_libraries(${_aula_test})
  add_test(NAME ${_aula_test} COMMAND ${_aula_test})
endforeach()

# The shipped example names /run and /var/lib/aula-sipd paths that a
# developer host lacks; whatever the host, a rejected configuration must say
# which setting failed instead of exiting silently.
add_test(NAME check_config_explains_rejection
         COMMAND aula-sipd --check-config
                 "${PROJECT_SOURCE_DIR}/config/aula-sipd.example.conf")
set_tests_properties(
  check_config_explains_rejection
  PROPERTIES PASS_REGULAR_EXPRESSION
             "configuration: valid|aula-sipd: configuration rejected: .+")

# Calls through the real PJSIP driver against a scripted peer on loopback. The
# driver is compiled a second time with short registration waits.
if(AULA_SIPD_ENABLE_PJSIP AND NOT CMAKE_CROSSCOMPILING)
  find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
  add_executable(call_driver pjsip/call_driver.c "${PROJECT_SOURCE_DIR}/src/sip/pjsip.c")
  target_include_directories(
    call_driver SYSTEM
    PRIVATE "$<TARGET_PROPERTY:aula_sipd_core,INCLUDE_DIRECTORIES>")
  target_include_directories(call_driver PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(call_driver PRIVATE aula_sipd_core)
  target_compile_options(
    call_driver PRIVATE "$<TARGET_PROPERTY:aula_sipd_core,COMPILE_OPTIONS>")
  target_compile_definitions(
    call_driver PRIVATE "$<TARGET_PROPERTY:aula_sipd_core,COMPILE_DEFINITIONS>"
                        AULA_PJSIP_REGISTRATION_RETRY_SECONDS=1)
  aula_sipd_apply_platform_libraries(call_driver)
  foreach(group Passwords Refreshes Endings Answers Requests Connections
                Registration)
    string(TOLOWER "test_calls_${group}" name)
    add_test(NAME "${name}"
             COMMAND "${Python3_EXECUTABLE}" -B
                     "${CMAKE_CURRENT_SOURCE_DIR}/pjsip/test_calls.py" "${group}")
    set_tests_properties(
      "${name}" PROPERTIES ENVIRONMENT "AULA_CALL_DRIVER=$<TARGET_FILE:call_driver>"
                           TIMEOUT 120)
  endforeach()
endif()
