cmake_minimum_required(VERSION 3.20)
project(winblockcache LANGUAGES C)

if(NOT WIN32)
    message(FATAL_ERROR "winblockcache targets Windows only (MSVC / WDK).")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Core dm-cache engine library (shared with winblockcache.sys KMDF driver)
add_library(winblockcache_core STATIC
    core/dmc_crc32c.c
    core/dmc_metadata.c
    core/dmc_smq.c
    core/dmc_engine.c
)
target_include_directories(winblockcache_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(winblockcache_core PRIVATE /W4 /WX)

# Win32 user-mode PAL
add_library(winblockcache_pal_user STATIC tools/pal_user.c)
target_include_directories(winblockcache_pal_user PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(winblockcache_pal_user PRIVATE /W4 /WX)

# Windows unit, SMQ, crash-recovery, oracle & multi-threaded live-toggle test suite
enable_testing()
add_executable(test_winblockcache tests/test_winblockcache.c)
target_link_libraries(test_winblockcache PRIVATE winblockcache_core winblockcache_pal_user)
target_compile_options(test_winblockcache PRIVATE /W4 /WX)
add_test(NAME winblockcache_core_tests COMMAND test_winblockcache)

# Workload simulator & benchmark CLI
add_executable(winblockcache_sim tools/winblockcache_sim.c)
target_link_libraries(winblockcache_sim PRIVATE winblockcache_core winblockcache_pal_user)
target_compile_options(winblockcache_sim PRIVATE /W4 /WX)

# Windows KMDF driver management CLI
add_executable(winblockcachectl cli/winblockcachectl.c)
target_include_directories(winblockcachectl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(winblockcachectl PRIVATE /W4 /WX)
