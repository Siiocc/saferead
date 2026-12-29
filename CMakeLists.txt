cmake_minimum_required(VERSION 3.21)
project(saferead VERSION 0.1.0 DESCRIPTION "Fast in-process memory reads that cannot crash (Windows x64)" LANGUAGES C CXX)

if(NOT MSVC OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "saferead needs MSVC: it relies on __try/__except around plain loads.")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "saferead supports x64 only.")
endif()

option(SAFEREAD_BUILD_TESTS "Build the saferead tests" ${PROJECT_IS_TOP_LEVEL})
option(SAFEREAD_BUILD_BENCH "Build the saferead benchmark" ${PROJECT_IS_TOP_LEVEL})

add_library(saferead STATIC src/reader.cpp src/seh_copy.c src/seh_copy.h include/saferead/saferead.hpp)
add_library(saferead::saferead ALIAS saferead)
target_compile_features(saferead PUBLIC cxx_std_20)
target_include_directories(saferead PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_options(saferead PRIVATE /W4 /WX /utf-8 /permissive-)

if(SAFEREAD_BUILD_TESTS)
    enable_testing()
    add_executable(saferead_tests tests/test_saferead.cpp)
    target_link_libraries(saferead_tests PRIVATE saferead::saferead)
    target_compile_options(saferead_tests PRIVATE /W4 /WX /utf-8 /permissive-)
    add_test(NAME saferead_tests COMMAND saferead_tests)
    set_tests_properties(saferead_tests PROPERTIES TIMEOUT 60)
endif()
if(SAFEREAD_BUILD_BENCH)
    add_executable(saferead_bench bench/bench.cpp)
    target_link_libraries(saferead_bench PRIVATE saferead::saferead)
    target_compile_options(saferead_bench PRIVATE /W4 /WX /utf-8 /permissive-)
endif()

include(GNUInstallDirs)
install(TARGETS saferead EXPORT saferead-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT saferead-targets NAMESPACE saferead:: FILE saferead-config.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/saferead)
