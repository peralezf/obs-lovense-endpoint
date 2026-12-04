find_package(Python3 3.8 COMPONENTS Interpreter QUIET)
if(NOT Python3_Interpreter_FOUND)
  add_test(NAME smart_transport COMMAND "${CMAKE_COMMAND}" -E false)
  set_tests_properties(smart_transport PROPERTIES SKIP_RETURN_CODE 1)
  return()
endif()

add_executable(smart_test_host tests/smart_test_host.cpp)
target_link_libraries(smart_test_host PRIVATE smartcam-core)

add_test(
  NAME smart_transport
  COMMAND
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/smart_transport.py"
    "$<TARGET_FILE:smart_test_host>"
)
set_tests_properties(smart_transport PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 60
)

# Hostile-traffic fuzz harness: needs a live smart_test_host (the script
# spawns it from the binary path and drives it over loopback WebSocket).
add_test(
  NAME fuzz_relay
  COMMAND
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz_relay.py"
    "$<TARGET_FILE:smart_test_host>"
)
set_tests_properties(fuzz_relay PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 120
)
