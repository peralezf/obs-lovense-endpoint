# Threading contract of the OBS dock (src/dock.cpp).
#
# The dock is a Qt6 widget: constructing it needs the OBS frontend and an
# event loop, so it is not linked into this test. tests/test_dock.cpp
# instead drives the exact ToyManager call pattern the dock uses
# (snapshot_all twice per tick, set_level_for, stop_all, and the Connect-PC
# list()/connected_count() readers) from a second thread while a writer
# thread mutates the registry — the interleaving TSan/ASan must clear.
#
# toy_ble.cpp is #included directly (same seam as toy_tests.cmake), so no
# adapter/bluetoothd/OBS runtime is needed. If Qt6 dev headers are absent
# the test exits 77 (CTest SKIP_RETURN_CODE) instead of failing.
#
# This snippet is include()d from the root CMakeLists, so use
# PROJECT_SOURCE_DIR.

find_package(Qt6 COMPONENTS Widgets QUIET)

add_executable(test_dock ${PROJECT_SOURCE_DIR}/tests/test_dock.cpp)
target_include_directories(test_dock PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(test_dock PRIVATE
  connect-protocol
  simpleble::simpleble
  OBS::libobs
  Threads::Threads
)
if(Qt6Widgets_FOUND)
  target_compile_definitions(test_dock PRIVATE TEST_DOCK_HAVE_QT=1)
  # Not required by the test body; linking keeps the "dock can exist"
  # gate honest if the widget ever gets exercised from here.
  target_link_libraries(test_dock PRIVATE Qt6::Widgets)
endif()
add_test(NAME dock COMMAND test_dock)
set_tests_properties(dock PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
