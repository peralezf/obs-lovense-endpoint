# White-box tests for the BLE toy layer's hardware-free logic (packet
# parsing, notify framing + flood cap, registry disconnect bookkeeping).
# test_toy.cpp #includes src/toy_ble.cpp directly to reach its
# anonymous-namespace helpers; toy_ble.cpp needs libobs solely for blog()
# and the SimpleBLE headers/types for Toy's members — no adapter, no
# bluetoothd, no BLE calls at test time.
#
# This snippet is include()d from the root CMakeLists, so use PROJECT_SOURCE_DIR.

add_executable(test_toy ${PROJECT_SOURCE_DIR}/tests/test_toy.cpp)
target_include_directories(test_toy PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(test_toy PRIVATE
  connect-protocol
  simpleble::simpleble
  OBS::libobs
  Threads::Threads
)
add_test(NAME toy COMMAND test_toy)
set_tests_properties(toy PROPERTIES TIMEOUT 60)
