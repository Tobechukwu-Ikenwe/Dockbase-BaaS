cmake_minimum_required(VERSION 3.25)
project(Dockbase LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DOCKBASE_BUILD_TESTS "Build Dockbase unit and integration tests" ON)
set(DOCKBASE_SANITIZER "" CACHE STRING "Sanitizer: address, undefined, or thread")

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Dockbase's HTTP server currently supports Linux only")
endif()

function(dockbase_strict_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endfunction()

if(DOCKBASE_SANITIZER)
    if(NOT DOCKBASE_SANITIZER MATCHES "^(address|undefined|thread)$")
        message(FATAL_ERROR "Unknown sanitizer: ${DOCKBASE_SANITIZER}")
    endif()
    add_compile_options(-fsanitize=${DOCKBASE_SANITIZER} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${DOCKBASE_SANITIZER})
endif()

find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto SSL)
find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)

include(FetchContent)

set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
set(HTTPLIB_TEST OFF CACHE BOOL "" FORCE)
set(HTTPLIB_REQUIRE_OPENSSL ON CACHE BOOL "" FORCE)
set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
FetchContent_Declare(cpp_httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG v0.66.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(cpp_httplib)

set(YYJSON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(YYJSON_BUILD_FUZZER OFF CACHE BOOL "" FORCE)
set(YYJSON_BUILD_MISC OFF CACHE BOOL "" FORCE)
set(YYJSON_BUILD_DOC OFF CACHE BOOL "" FORCE)
set(YYJSON_INSTALL OFF CACHE BOOL "" FORCE)
set(YYJSON_READER_DEPTH_LIMIT 64 CACHE STRING "" FORCE)
set(YYJSON_WRITER_DEPTH_LIMIT 64 CACHE STRING "" FORCE)
FetchContent_Declare(yyjson
    GIT_REPOSITORY https://github.com/ibireme/yyjson.git
    GIT_TAG 0.13.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(yyjson)

add_library(dockbase_store src/dockbase/sqlite_store.cpp)
target_include_directories(dockbase_store PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(dockbase_store PUBLIC SQLite::SQLite3)
dockbase_strict_warnings(dockbase_store)

add_library(dockbase_server_support
    src/server/config.cpp
    src/server/crypto.cpp
    src/server/schema.cpp
    src/server/file_store.cpp
    src/server/service.cpp
    src/server/http_api.cpp)
target_include_directories(dockbase_server_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(dockbase_server_support
    PRIVATE httplib::httplib yyjson OpenSSL::Crypto OpenSSL::SSL Threads::Threads
            dockbase_store)
dockbase_strict_warnings(dockbase_server_support)

add_executable(dockbase-server src/server/main.cpp)
target_link_libraries(dockbase-server PRIVATE dockbase_server_support)
dockbase_strict_warnings(dockbase-server)
install(TARGETS dockbase-server RUNTIME DESTINATION bin)

enable_testing()
if(DOCKBASE_BUILD_TESTS)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(googletest)
    include(GoogleTest)

    function(dockbase_add_gtest target source library)
        add_executable(${target} ${source})
        target_link_libraries(${target} PRIVATE ${library} GTest::gtest_main)
        dockbase_strict_warnings(${target})
        gtest_discover_tests(${target}
            TEST_PREFIX "${target}/"
            PROPERTIES LABELS "unit;integration")
    endfunction()

    dockbase_add_gtest(dockbase_store_tests
        tests/server/sqlite_store_tests.cpp dockbase_store)
    dockbase_add_gtest(dockbase_config_tests
        tests/server/config_tests.cpp dockbase_server_support)
    dockbase_add_gtest(dockbase_schema_tests
        tests/server/schema_tests.cpp dockbase_server_support)
    dockbase_add_gtest(dockbase_service_tests
        tests/server/service_tests.cpp dockbase_server_support)
    dockbase_add_gtest(dockbase_file_store_tests
        tests/server/file_store_tests.cpp dockbase_server_support)
    dockbase_add_gtest(dockbase_http_tests
        tests/server/http_api_tests.cpp dockbase_server_support)
    target_link_libraries(dockbase_http_tests PRIVATE httplib::httplib)

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME dockbase_process_tests
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/server/server_process_tests.py
                $<TARGET_FILE:dockbase-server>)
    set_tests_properties(dockbase_process_tests
        PROPERTIES LABELS "integration;server;restart")
    add_test(NAME dockbase_backup_tests
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/server/backup_tests.py)
    set_tests_properties(dockbase_backup_tests
        PROPERTIES LABELS "integration;backup")
    add_test(NAME dockbase_admin_process_tests
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/server/admin_process_tests.py
                $<TARGET_FILE:dockbase-server>)
    set_tests_properties(dockbase_admin_process_tests
        PROPERTIES LABELS "integration;admin;restart")
endif()
