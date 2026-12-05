# Transport tests for the Connect-PC endpoint (origin gate + control socket).
# connect_server.cpp is compiled into the test directly because it is otherwise
# only part of the OBS module target; it needs libobs solely for blog().
#
# This snippet is include()d from the root CMakeLists, so use PROJECT_SOURCE_DIR.

add_executable(test_connect_server
  ${PROJECT_SOURCE_DIR}/tests/test_connect_server.cpp
  ${PROJECT_SOURCE_DIR}/src/connect_server.cpp
)
# ctest -R connect runs both suites; do not leave the protocol test unbuilt.
add_dependencies(test_connect_server test_connect)
target_include_directories(test_connect_server PRIVATE
  ${PROJECT_SOURCE_DIR}/src
  ${WEBSOCKETPP_INCLUDE_DIR}
  ${NLOHMANN_JSON_INCLUDE_DIR}
  ${Boost_INCLUDE_DIRS}
)
target_link_libraries(test_connect_server PRIVATE
  connect-protocol
  OBS::libobs
  Threads::Threads
)
add_test(NAME connect_server COMMAND test_connect_server)
set_tests_properties(connect_server PROPERTIES TIMEOUT 60)

# Fuzzer harness: real ConnectServer on an ephemeral port, driven by
# tests/connect_fuzz.py (HTTP + /ws abuse, origin matrix, liveness checks).
add_executable(connect_test_host
  ${PROJECT_SOURCE_DIR}/tests/connect_test_host.cpp
  ${PROJECT_SOURCE_DIR}/src/connect_server.cpp
)
add_dependencies(connect_test_host connect-protocol)
target_include_directories(connect_test_host PRIVATE
  ${PROJECT_SOURCE_DIR}/src
  ${WEBSOCKETPP_INCLUDE_DIR}
  ${NLOHMANN_JSON_INCLUDE_DIR}
  ${Boost_INCLUDE_DIRS}
)
target_link_libraries(connect_test_host PRIVATE
  connect-protocol
  OBS::libobs
  Threads::Threads
)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME connect_fuzz
    COMMAND ${Python3_EXECUTABLE}
      ${PROJECT_SOURCE_DIR}/tests/connect_fuzz.py
      $<TARGET_FILE:connect_test_host>
  )
  set_tests_properties(connect_fuzz PROPERTIES
    TIMEOUT 120
    SKIP_RETURN_CODE 77
  )
  # Regression matrix for the control-link level clamp (v semantics).
  add_test(NAME regress_ws_v_clamp
    COMMAND ${Python3_EXECUTABLE}
      ${PROJECT_SOURCE_DIR}/tests/test_regress_ws_v_clamp.py
      $<TARGET_FILE:connect_test_host>
  )
  set_tests_properties(regress_ws_v_clamp PROPERTIES
    TIMEOUT 120
    SKIP_RETURN_CODE 77
  )
endif()
