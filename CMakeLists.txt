# Builds the parts of this kit that stand on their own: the relay server and the wire-format test.
# The rest (src/netplay, src/ui) builds inside a host game; see docs/INTEGRATION.md.
cmake_minimum_required(VERSION 3.20)
project(ds-wireless-netplay CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(fsr-relay src/relay/relay_main.cpp)
target_include_directories(fsr-relay PRIVATE src/netplay)
if(WIN32)
  target_link_libraries(fsr-relay PRIVATE ws2_32)
  if(NOT MSVC)
    target_link_options(fsr-relay PRIVATE -static -static-libgcc -static-libstdc++)
  endif()
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(test_protocol tests/test_protocol.cpp)
  target_include_directories(test_protocol PRIVATE src/netplay)
  add_test(NAME protocol COMMAND test_protocol)
endif()
