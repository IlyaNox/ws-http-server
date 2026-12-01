find_package(GTest CONFIG QUIET)
if(NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.15.2
    URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
  )
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()

include(GoogleTest)

add_executable(store_tests store_test.cpp)
target_compile_options(store_tests PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(store_tests PRIVATE store GTest::gtest_main)
gtest_discover_tests(store_tests)

add_executable(parser_tests parser_test.cpp)
target_compile_options(parser_tests PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(parser_tests PRIVATE http GTest::gtest_main)
gtest_discover_tests(parser_tests)

add_executable(router_tests router_test.cpp)
target_compile_options(router_tests PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(router_tests PRIVATE api GTest::gtest_main)
gtest_discover_tests(router_tests)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME http_integration COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/integration.py $<TARGET_FILE:server> --clients 48 --iterations 20)
set_tests_properties(http_integration PROPERTIES TIMEOUT 45)
