cmake_minimum_required(VERSION 3.21)
project(obs-lovense-endpoint VERSION 1.2.10 LANGUAGES C CXX)

if(POLICY CMP0167)
  cmake_policy(SET CMP0167 NEW)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(libobs REQUIRED)
find_package(obs-frontend-api REQUIRED)
find_package(Qt6 COMPONENTS Widgets REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(Boost REQUIRED)

# Target name moved between OBS versions (namespaced in 33).
if(TARGET OBS::obs-frontend-api)
  set(LOVENSE_FRONTEND_API OBS::obs-frontend-api)
else()
  set(LOVENSE_FRONTEND_API obs-frontend-api::obs-frontend-api)
endif()

set(CMAKE_AUTOMOC ON)

find_path(WEBSOCKETPP_INCLUDE_DIR websocketpp/server.hpp)
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp)
if(NOT WEBSOCKETPP_INCLUDE_DIR)
  message(FATAL_ERROR "websocketpp headers were not found")
endif()
if(NOT NLOHMANN_JSON_INCLUDE_DIR)
  message(FATAL_ERROR "nlohmann-json headers were not found")
endif()

include(FetchContent)
# SimpleBLE (BSD-3) — BlueZ (today) / WinRT (future Windows builds) BLE used
# by the Connect-PC toy module. Pinned; override with -DSIMPLEBLE_TAG=.
set(SIMPLEBLE_TAG "v1.4.0" CACHE STRING "SimpleBLE version to vendor")
FetchContent_Declare(simpleble
  GIT_REPOSITORY https://github.com/SimpleBLE/SimpleBLE.git
  GIT_TAG ${SIMPLEBLE_TAG}
  SOURCE_SUBDIR simpleble
)
set(SIMPLEBLE_INSTALL OFF)
FetchContent_MakeAvailable(simpleble)

add_library(smartcam-core STATIC
  src/smart_server.cpp
  src/lovense_websocket_common.cpp
)
target_include_directories(smartcam-core
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
  PRIVATE ${WEBSOCKETPP_INCLUDE_DIR} ${NLOHMANN_JSON_INCLUDE_DIR} ${Boost_INCLUDE_DIRS}
)
target_link_libraries(smartcam-core
  PUBLIC OpenSSL::SSL OpenSSL::Crypto Threads::Threads
)

# Connect-PC protocol logic: OBS-free so tests link it alone.
add_library(connect-protocol STATIC
  src/connect_protocol.cpp
)
target_include_directories(connect-protocol
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
  PRIVATE ${NLOHMANN_JSON_INCLUDE_DIR}
)
target_link_libraries(connect-protocol PUBLIC Threads::Threads)

add_library(obs-lovense-endpoint MODULE
  src/endpoint.cpp
  src/connect_server.cpp
  src/toy_ble.cpp
  src/dock.cpp
)
target_link_libraries(obs-lovense-endpoint PRIVATE
  smartcam-core
  connect-protocol
  simpleble::simpleble
  Qt6::Widgets
  ${LOVENSE_FRONTEND_API}
  OBS::libobs
)
set_target_properties(obs-lovense-endpoint PROPERTIES
  PREFIX ""
  OUTPUT_NAME "obs-lovense-endpoint"
)

add_executable(test_connect tests/test_connect.cpp)
target_link_libraries(test_connect PRIVATE connect-protocol)
add_test(NAME connect COMMAND test_connect)

enable_testing()

# Additional test suites live in self-contained snippets under tests/, so that
# separate workstreams can add tests without editing this file.
file(GLOB LOVENSE_TEST_SNIPPETS CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cmake")
foreach(snippet ${LOVENSE_TEST_SNIPPETS})
  include(${snippet})
endforeach()

install(TARGETS obs-lovense-endpoint
  LIBRARY DESTINATION bin/64bit
)
install(FILES obs.json DESTINATION .)
install(FILES data/locale/en-US.ini DESTINATION data/locale)
