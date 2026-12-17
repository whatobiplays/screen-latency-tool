cmake_minimum_required(VERSION 3.22.1)
project(screen_latency_native LANGUAGES C CXX)

option(SCREEN_LATENCY_TEST_SMOKE "Enable the isolated software input smoke harness." OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(stimulus_core STATIC stimulus_state.cpp)
target_include_directories(stimulus_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
if(SCREEN_LATENCY_TEST_SMOKE)
    target_compile_definitions(stimulus_core PUBLIC SCREEN_LATENCY_TEST_SMOKE=1)
endif()
target_compile_options(stimulus_core PRIVATE -Wall -Wextra -Wpedantic)

if(ANDROID)
    find_package(game-activity REQUIRED CONFIG)

    add_library(screen_latency SHARED
        game_activity_main.cpp
        native_bridge.cpp
        vulkan_renderer.cpp
    )
    target_include_directories(screen_latency PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    if(SCREEN_LATENCY_TEST_SMOKE)
        target_compile_definitions(screen_latency PRIVATE SCREEN_LATENCY_TEST_SMOKE=1)
    endif()
    target_link_libraries(screen_latency PRIVATE
        stimulus_core
        game-activity::game-activity_static
        android
        log
        vulkan
    )
    target_link_options(screen_latency PRIVATE
        "-Wl,-u,Java_com_google_androidgamesdk_GameActivity_initializeNativeCode"
    )
    target_compile_options(screen_latency PRIVATE -Wall -Wextra -Wpedantic)
else()
    include(CTest)
    if(BUILD_TESTING)
        find_package(Threads REQUIRED)

        function(screen_latency_enable_test_assertions target)
            if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
                target_compile_options(${target} PRIVATE -UNDEBUG)
            elseif(MSVC)
                target_compile_options(${target} PRIVATE /UNDEBUG)
            else()
                message(FATAL_ERROR
                    "Native host tests require a compiler option that keeps assertions enabled")
            endif()
        endfunction()

        add_executable(stimulus_state_test stimulus_state_test.cpp)
        target_link_libraries(stimulus_state_test PRIVATE stimulus_core Threads::Threads)
        screen_latency_enable_test_assertions(stimulus_state_test)
        add_test(NAME stimulus_state_test COMMAND stimulus_state_test)

        add_executable(native_input_identity_release_test native_input_identity_test.cpp)
        target_include_directories(native_input_identity_release_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}"
        )
        screen_latency_enable_test_assertions(native_input_identity_release_test)
        add_test(NAME native_input_identity_release_test
            COMMAND native_input_identity_release_test)

        add_executable(native_input_identity_smoke_test native_input_identity_test.cpp)
        target_include_directories(native_input_identity_smoke_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}"
        )
        target_compile_definitions(native_input_identity_smoke_test PRIVATE
            SCREEN_LATENCY_TEST_SMOKE=1
        )
        screen_latency_enable_test_assertions(native_input_identity_smoke_test)
        add_test(NAME native_input_identity_smoke_test
            COMMAND native_input_identity_smoke_test)

        add_executable(vulkan_retirement_policy_test vulkan_retirement_policy_test.cpp)
        target_include_directories(vulkan_retirement_policy_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}"
        )
        screen_latency_enable_test_assertions(vulkan_retirement_policy_test)
        add_test(NAME vulkan_retirement_policy_test
            COMMAND vulkan_retirement_policy_test)

        add_executable(vulkan_maintenance_diagnostics_test
            vulkan_maintenance_diagnostics_test.cpp)
        target_include_directories(vulkan_maintenance_diagnostics_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}"
        )
        target_link_libraries(vulkan_maintenance_diagnostics_test PRIVATE Threads::Threads)
        screen_latency_enable_test_assertions(vulkan_maintenance_diagnostics_test)
        add_test(NAME vulkan_maintenance_diagnostics_test
            COMMAND vulkan_maintenance_diagnostics_test)

        add_executable(renderer_process_admission_test
            renderer_process_admission_test.cpp)
        target_include_directories(renderer_process_admission_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}"
        )
        target_link_libraries(renderer_process_admission_test PRIVATE Threads::Threads)
        target_compile_definitions(renderer_process_admission_test PRIVATE
            SCREEN_LATENCY_TESTING=1)
        screen_latency_enable_test_assertions(renderer_process_admission_test)
        add_test(NAME renderer_process_admission_test
            COMMAND renderer_process_admission_test)
    endif()
endif()
