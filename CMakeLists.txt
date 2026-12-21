cmake_minimum_required(VERSION 3.16)
project(disk-cleaner VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(yaml-cpp CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

add_library(disk_cleaner_core
    src/config.cpp
    src/policy.cpp
    src/filesystem.cpp
    src/engine.cpp
    src/audit.cpp)
target_include_directories(disk_cleaner_core PUBLIC include)
target_compile_options(disk_cleaner_core PRIVATE -Wall -Wextra -Wpedantic)
if(TARGET yaml-cpp::yaml-cpp)
    target_link_libraries(disk_cleaner_core PUBLIC yaml-cpp::yaml-cpp)
else()
    target_link_libraries(disk_cleaner_core PUBLIC yaml-cpp)
endif()

add_executable(disk-cleaner src/main.cpp)
target_compile_options(disk-cleaner PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(disk-cleaner PRIVATE disk_cleaner_core spdlog::spdlog)
install(TARGETS disk-cleaner RUNTIME DESTINATION bin)
install(FILES config/config.yaml systemd/disk-cleaner.service DESTINATION share/disk-cleaner)

include(CTest)
if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(disk_cleaner_tests
        tests/test_config.cpp
        tests/test_policy.cpp
        tests/test_filesystem.cpp
        tests/test_engine.cpp
        tests/test_audit.cpp)
    if(TARGET GTest::gtest_main)
        target_link_libraries(disk_cleaner_tests PRIVATE disk_cleaner_core GTest::gtest_main)
    else()
        target_link_libraries(disk_cleaner_tests PRIVATE disk_cleaner_core GTest::Main)
    endif()
    add_test(NAME disk_cleaner_tests COMMAND disk_cleaner_tests)
    set_tests_properties(disk_cleaner_tests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME sample_config COMMAND disk-cleaner --check --config "${CMAKE_CURRENT_SOURCE_DIR}/config/config.yaml")
endif()
