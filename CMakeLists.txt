cmake_minimum_required(VERSION 3.25)

project(hermes_cpp VERSION 0.1.0 LANGUAGES CXX)

include(FetchContent)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/web")
foreach(asset IN ITEMS index.html style.css app.js config.js)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/web/${asset}"
        "${CMAKE_CURRENT_BINARY_DIR}/web/${asset}"
        COPYONLY
    )
endforeach()
file(TO_CMAKE_PATH "${CMAKE_CURRENT_BINARY_DIR}/web" HERMES_WEB_UI_DEFAULT_ROOT)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(CURL 7.85 REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
if(NOT TARGET SQLite3::SQLite3 AND TARGET SQLite::SQLite3)
    add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif()
find_package(nlohmann_json 3.11 QUIET)
if(NOT nlohmann_json_FOUND)
    FetchContent_Declare(
        nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG v3.12.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

find_package(httplib CONFIG QUIET)
if(NOT httplib_FOUND)
    set(HTTPLIB_TEST OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_INSTALL OFF CACHE BOOL "" FORCE)
    set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
        cpp_httplib
        GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
        GIT_TAG v0.20.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(cpp_httplib)
endif()

add_library(hermes_core
    src/activity_audit_store.cpp
    src/approval_store.cpp
    src/account_store.cpp
    src/browser_use_client.cpp
    src/computer_use_client.cpp
    src/curl_http_client.cpp
    src/llm_provider_store.cpp
    src/monitor_reporter.cpp
    src/openai_compatible_provider.cpp
    src/oidc_userinfo.cpp
    src/qdrant_rag_store.cpp
    src/server.cpp
    src/session_store.cpp
    src/settings_store.cpp
    src/sse_decoder.cpp
    src/tool_registry.cpp
)
target_include_directories(hermes_core PUBLIC include)
target_compile_definitions(
    hermes_core
    PRIVATE HERMES_WEB_UI_DEFAULT_ROOT="${HERMES_WEB_UI_DEFAULT_ROOT}"
)
target_link_libraries(hermes_core
    PUBLIC
        CURL::libcurl
        httplib::httplib
        OpenSSL::Crypto
        SQLite3::SQLite3
        nlohmann_json::nlohmann_json
)
target_compile_features(hermes_core PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(hermes_core PRIVATE /W4 /WX /permissive-)
else()
    target_compile_options(hermes_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(hermes-cpp src/main.cpp)
target_link_libraries(hermes-cpp PRIVATE hermes_core)

if(WIN32)
    add_executable(
        seraph-computer-bridge
        src/computer_bridge_main.cpp
        src/orca_computer_provider.cpp
    )
    target_include_directories(seraph-computer-bridge PRIVATE include)
    target_link_libraries(
        seraph-computer-bridge
        PRIVATE httplib::httplib nlohmann_json::nlohmann_json
    )
    target_compile_features(seraph-computer-bridge PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(seraph-computer-bridge PRIVATE /W4 /WX /permissive-)
    else()
        target_compile_options(
            seraph-computer-bridge PRIVATE -Wall -Wextra -Wpedantic -Werror
        )
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)

    add_executable(hermes-tests
        tests/test_activity_audit_store.cpp
        tests/test_monitor_reporter.cpp
        tests/test_approval_store.cpp
        tests/test_account_store.cpp
        tests/test_browser_use_client.cpp
        tests/test_computer_use_client.cpp
        tests/test_main.cpp
        tests/test_llm_provider_store.cpp
        tests/test_openai_compatible_provider.cpp
        tests/test_oidc_userinfo.cpp
        tests/test_qdrant_rag_store.cpp
        tests/test_session_store.cpp
        tests/test_settings_store.cpp
        tests/test_sse_decoder.cpp
        tests/test_tool_registry.cpp
    )
    target_link_libraries(hermes-tests PRIVATE hermes_core)
    if(MSVC)
        target_compile_options(hermes-tests PRIVATE /W4 /WX /permissive-)
    else()
        target_compile_options(hermes-tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME hermes-unit COMMAND hermes-tests)
    add_test(
        NAME hermes-cli-integration
        COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli_integration.py"
            "$<TARGET_FILE:hermes-cpp>"
    )
    set_tests_properties(hermes-cli-integration PROPERTIES TIMEOUT 30)
    add_test(
        NAME hermes-server-integration
        COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_server_integration.py"
            "$<TARGET_FILE:hermes-cpp>"
    )
    set_tests_properties(hermes-server-integration PROPERTIES TIMEOUT 60)
    add_test(
        NAME hermes-deployment-contract
        COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_deployment.py"
            "${CMAKE_CURRENT_SOURCE_DIR}"
    )
endif()
