cmake_minimum_required(VERSION 3.16)
project(winblockcache LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(DMC_ENABLE_SANITIZERS "Enable ASan and UBSan on GCC/Clang" OFF)

# Portable OS-independent core library (shared by Windows KMDF driver & user tools)
add_library(winblockcache_core STATIC
    core/dmc_crc32c.c
    core/dmc_metadata.c
    core/dmc_smq.c
    core/dmc_engine.c
)
target_include_directories(winblockcache_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(MSVC)
    target_compile_options(winblockcache_core PRIVATE /W4 /WX)
else()
    target_compile_options(winblockcache_core PRIVATE -Wall -Wextra -Werror -Wshadow -Wconversion)
    if(DMC_ENABLE_SANITIZERS)
        target_compile_options(winblockcache_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(winblockcache_core PUBLIC -fsanitize=address,undefined)
    endif()
endif()

# User-mode PAL
add_library(winblockcache_pal_user STATIC tools/pal_user.c)
target_include_directories(winblockcache_pal_user PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(winblockcache_pal_user PUBLIC Threads::Threads)
endif()

# Unit, SMQ, crash-recovery & randomized oracle test suite
enable_testing()
add_executable(test_winblockcache tests/test_winblockcache.c)
target_link_libraries(test_winblockcache PRIVATE winblockcache_core winblockcache_pal_user)
add_test(NAME winblockcache_core_tests COMMAND test_winblockcache)

# Portable simulator / benchmark CLI (built when tools/winblockcache_sim.c exists)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/winblockcache_sim.c")
    add_executable(winblockcache_sim tools/winblockcache_sim.c)
    target_link_libraries(winblockcache_sim PRIVATE winblockcache_core winblockcache_pal_user)
endif()

# Windows user-mode driver management CLI (built on Windows)
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cli/winblockcachectl.c")
    add_executable(winblockcachectl cli/winblockcachectl.c)
    target_include_directories(winblockcachectl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
endif()
