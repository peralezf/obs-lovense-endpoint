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
