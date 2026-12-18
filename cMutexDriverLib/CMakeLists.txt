# ##############################################################################
# CMakeLists.txt — cMutexDriver
#
# Builds the mutex driver library (cMutexDriver) as either a static or shared
# library depending on the COMPILE_MUTEX_DRIVER_LIBRARY_STATIC flag set by the
# parent CMakeLists.txt.
#
# Library layout:
#   source/       — private implementation (.c files compiled into the library)
#   include/      — private headers (only visible inside this library)
#   publicInclude/— public API headers (propagated to all consumers via PUBLIC)
#
# Dependencies:
#   commonMacros  — header-only INTERFACE target providing shared project macros
#   commonTypes   — header-only INTERFACE target providing shared project types.
#   MUTEX_BACKEND_PTHREAD additionally links against the system pthread library.
#   MUTEX_BACKEND_WIN32 needs nothing extra (CRITICAL_SECTION is in kernel32,
#   already linked by default on Windows).
#
# Version header:
#   cMutexDriverVersion.h is auto-generated into the build tree on every
#   cmake --build invocation via generateVersion.cmake. It is written to:
#     <publicInclude>/generated/cMutexDriverVersion.h
#   and exposes MUTEX_DRIVER_VERSION_MAJOR/MINOR/PATCH/BUILD_TYPE/STRING.
#   A stub is written at configure time so the file exists for dep scanning.
#
# Unit tests:
#   Conditionally compiled when UNIT_TESTS is ON and the test source file
#   unittest/cMutexDriver_test.cpp exists. Linked against GTest::gtest_main
#   and discovered automatically via gtest_discover_tests().
# ##############################################################################

# --- Version header setup -----------------------------------------------------
set(VERSION_HEADER_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/publicInclude/generated)
set(VERSION_HEADER_FILE ${VERSION_HEADER_DIR}/cMutexDriverVersion.h)

if( COMPILE_MUTEX_DRIVER_LIBRARY_STATIC )
    set(MUTEX_DRIVER_BUILD_TYPE "STATIC")
    set(MUTEX_DRIVER_BUILD_TYPE_ENUM STATIC_LIBRARY_BUILD)
else()
    set(MUTEX_DRIVER_BUILD_TYPE "DYNAMIC")
    set(MUTEX_DRIVER_BUILD_TYPE_ENUM DYNAMIC_LIBRARY_BUILD)
endif()

# Write a stub at configure time so the path exists and dependency scanning works
# before the real file is generated on the first build.
file(MAKE_DIRECTORY ${VERSION_HEADER_DIR})
if(NOT EXISTS ${VERSION_HEADER_FILE})
    file(WRITE ${VERSION_HEADER_FILE}
        "/* Stub — replaced at build time by generateVersion.cmake */\n"
        "#ifndef C_MUTEX_DRIVER_VERSION_H\n"
        "#define C_MUTEX_DRIVER_VERSION_H\n"
        "#endif /* C_MUTEX_DRIVER_VERSION_H */\n"
    )
endif()
# ------------------------------------------------------------------------------


if( COMPILE_MUTEX_DRIVER_LIBRARY_STATIC )
    add_library(${MUTEX_DRIVER_LIBRARY_NAME} STATIC
        source/cMutexDriver.c
    )
else()
    add_library(${MUTEX_DRIVER_LIBRARY_NAME} SHARED
        source/cMutexDriver.c
    )
endif()

target_include_directories(${MUTEX_DRIVER_LIBRARY_NAME}
    PRIVATE
        include
    PUBLIC
        publicInclude
)

target_link_libraries(${MUTEX_DRIVER_LIBRARY_NAME}
    PUBLIC
        cCommonMacros
        cCommonTypes
)

# sMutex_t uses _Alignas/_Alignof, so anything that includes the mutex headers
# (e.g. cCircularBufferDriver) also needs C11. PUBLIC propagates that to
# consumers -- the top-level CMAKE_C_STANDARD only applies inside this project.
target_compile_features(${MUTEX_DRIVER_LIBRARY_NAME} PUBLIC c_std_11)

# --- POSIX (pthread backend) build settings ----------------------------------
# cmutexdriver_apply_posix_settings(<target>) gives a target that compiles
# source/cMutexDriver.c what MUTEX_BACKEND_PTHREAD needs on a POSIX system
# (Linux, macOS, the BSDs). Does nothing elsewhere: Windows uses Win32, and
# bare-metal/RTOS cross builds (CMAKE_SYSTEM_NAME Generic, Zephyr...) aren't
# UNIX. A function so every build of the driver gets identical settings --
# CMake functions are global, so cCircularBufferDriver's own copies of the
# driver call it too.
#   - Threads::Threads: link pthreads (PUBLIC -- users of the library need it).
#   - _POSIX_C_SOURCE=200809L: exposes clock_gettime() and
#     pthread_mutex_timedlock(). A feature macro has to be defined before the
#     *first* system header of the file, which only a compile definition can
#     promise -- it used to be set in cMutexDriverPub.h, after <stdint.h> and
#     <stdbool.h>, where glibc could already have ignored it, and from where
#     it leaked into every file including the header. PRIVATE: only
#     cMutexDriver.c makes those calls; the public header just needs the
#     pthread_mutex_t type, which <pthread.h> always declares.
#   - pthread_mutex_clocklock() (glibc 2.30+, declared under _GNU_SOURCE):
#     if present, mutexLock()'s timeout runs on the monotonic clock, so a
#     change to the system time can't stretch or cut short the wait.
#     Otherwise the driver falls back to pthread_mutex_timedlock() and the
#     wall clock. Also PRIVATE.
include(CheckSymbolExists)
function(cmutexdriver_apply_posix_settings TARGET_NAME)
    if( WIN32 OR NOT UNIX )
        return()
    endif()

    find_package(Threads)
    if( Threads_FOUND )
        target_link_libraries(${TARGET_NAME} PUBLIC Threads::Threads)
    endif()

    target_compile_definitions(${TARGET_NAME} PRIVATE _POSIX_C_SOURCE=200809L)

    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
    set(CMAKE_REQUIRED_LIBRARIES ${CMAKE_THREAD_LIBS_INIT})
    check_symbol_exists(pthread_mutex_clocklock "pthread.h" MUTEX_HAVE_PTHREAD_MUTEX_CLOCKLOCK)
    if( MUTEX_HAVE_PTHREAD_MUTEX_CLOCKLOCK )
        target_compile_definitions(${TARGET_NAME}
            PRIVATE
                _GNU_SOURCE
                MUTEX_HAVE_PTHREAD_MUTEX_CLOCKLOCK
        )
    endif()
endfunction()

cmutexdriver_apply_posix_settings(${MUTEX_DRIVER_LIBRARY_NAME})

# Propagate UNIT_TESTS as a compile definition (PUBLIC so it also reaches anything
# that links this library, e.g. cMutexDriverTest below) so the test-only reset
# hook (resetMutexDriverForTest) compiles in. It is absent whenever UNIT_TESTS
# is OFF, so it never ships in a release build.
if( UNIT_TESTS )
    target_compile_definitions(${MUTEX_DRIVER_LIBRARY_NAME}
        PUBLIC
            UNIT_TESTS
    )
endif()

# Expose the generated header directory so consumers can #include it
target_include_directories(${MUTEX_DRIVER_LIBRARY_NAME}
    PUBLIC
        ${VERSION_HEADER_DIR}
)

# Always regenerate cMutexDriverVersion.h at every build invocation.
# add_custom_target runs unconditionally (no output tracking), ensuring a
# fresh timestamp in PATCH on every cmake --build call.
add_custom_target(GenerateMutexDriverVersion ALL
    COMMAND ${CMAKE_COMMAND}
        -DVERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        -DVERSION_MINOR=${PROJECT_VERSION_MINOR}
        -DVERSION_PATCH=${PROJECT_VERSION_PATCH}
        -DVERSION_BUILD_TYPE=${MUTEX_DRIVER_BUILD_TYPE}
        -DVERSION_BUILD_TYPE_ENUM=${MUTEX_DRIVER_BUILD_TYPE_ENUM}
        -DOUTPUT_FILE=${VERSION_HEADER_FILE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/generateVersion.cmake
    COMMENT "Regenerating cMutexDriverVersion.h"
    VERBATIM
)

# Ensure the header exists before the library sources are compiled
add_dependencies(${MUTEX_DRIVER_LIBRARY_NAME} GenerateMutexDriverVersion)


if( UNIT_TESTS AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/unittest/cMutexDriver_test.cpp )
    add_executable(
        cMutexDriverTest
        unittest/cMutexDriver_test.cpp
    )

    target_include_directories(cMutexDriverTest
        PRIVATE
            include
        ../../cCommonMacros/include
        ../../cCommonTypes/include
    )

    target_link_libraries(
        cMutexDriverTest
        ${MUTEX_DRIVER_LIBRARY_NAME}
        GTest::gtest_main
    )

    include(GoogleTest)
    gtest_discover_tests(cMutexDriverTest)

    # --- Same tests against MUTEX_BACKEND_CUSTOM ------------------------------
    # The library above uses whatever backend this machine auto-detects (Win32
    # here), so the bare-metal backend's code -- the critical-section lock flag
    # and the yield/timeout logic -- would otherwise never be compiled or run
    # by any test. This builds a second copy of the driver forced to the custom
    # backend and runs the same test file against it. It also turns on the
    # optional MUTEX_STRUCT_ALIGNMENT_BYTES (off by default) so that code path
    # is compiled and its layout tests run somewhere, and it turns on
    # MUTEX_ALLOW_TRY_LOCK_FROM_ISR (off by default) so the "mutexTryLock()
    # from an ISR is allowed" path is tested here while the default build
    # tests the "rejected" path. It also runs the IRQ tracker as a two-core
    # part (unittest/irqTrackerTestPort.h, pulled in through AG_PORT_HEADER)
    # so the per-core rows are tested, while the default build tests the
    # per-thread desktop mode. All are PUBLIC so the test sees the same
    # sMutex_t layout and settings the library was built with.
    add_library(cMutexDriverCustomBackend STATIC
        source/cMutexDriver.c
    )
    target_include_directories(cMutexDriverCustomBackend
        PRIVATE
            include
        PUBLIC
            publicInclude
            ${VERSION_HEADER_DIR}
            unittest
    )
    target_link_libraries(cMutexDriverCustomBackend
        PUBLIC
            cCommonMacros
            cCommonTypes
    )
    target_compile_features(cMutexDriverCustomBackend PUBLIC c_std_11)
    target_compile_definitions(cMutexDriverCustomBackend
        PUBLIC
            UNIT_TESTS
            MUTEX_BACKEND=MUTEX_BACKEND_CUSTOM
            MUTEX_STRUCT_ALIGNMENT_BYTES=32
            MUTEX_ALLOW_TRY_LOCK_FROM_ISR=DEF_TRUE
            "AG_PORT_HEADER=\"irqTrackerTestPort.h\""
            # ...and with logging compiled out, so that path is built and tested.
            MUTEX_LOGGING_ENABLED=DEF_FALSE
    )
    add_dependencies(cMutexDriverCustomBackend GenerateMutexDriverVersion)

    add_executable(
        cMutexDriverCustomBackendTest
        unittest/cMutexDriver_test.cpp
    )
    target_include_directories(cMutexDriverCustomBackendTest
        PRIVATE
            include
        ../../cCommonMacros/include
        ../../cCommonTypes/include
    )
    target_link_libraries(
        cMutexDriverCustomBackendTest
        cMutexDriverCustomBackend
        GTest::gtest_main
    )
    gtest_discover_tests(cMutexDriverCustomBackendTest)

    # --- Custom backend again, with owner tracking ------------------------------
    # MUTEX_CUSTOM_CURRENT_THREAD_ID (the scheduler hook that lets the custom
    # backend know who holds a mutex) is optional, so both ways are tested:
    # the build above leaves it out, this one defines it through
    # unittest/customOwnerTestPort.h, which turns on the ownership tests.
    add_library(cMutexDriverCustomOwner STATIC
        source/cMutexDriver.c
    )
    target_include_directories(cMutexDriverCustomOwner
        PRIVATE
            include
        PUBLIC
            publicInclude
            ${VERSION_HEADER_DIR}
            unittest
    )
    target_link_libraries(cMutexDriverCustomOwner
        PUBLIC
            cCommonMacros
            cCommonTypes
    )
    target_compile_features(cMutexDriverCustomOwner PUBLIC c_std_11)
    target_compile_definitions(cMutexDriverCustomOwner
        PUBLIC
            UNIT_TESTS
            MUTEX_BACKEND=MUTEX_BACKEND_CUSTOM
            MUTEX_ALLOW_TRY_LOCK_FROM_ISR=DEF_TRUE
            "AG_PORT_HEADER=\"customOwnerTestPort.h\""
    )
    add_dependencies(cMutexDriverCustomOwner GenerateMutexDriverVersion)

    add_executable(
        cMutexDriverCustomOwnerTest
        unittest/cMutexDriver_test.cpp
    )
    target_include_directories(cMutexDriverCustomOwnerTest
        PRIVATE
            include
        ../../cCommonMacros/include
        ../../cCommonTypes/include
    )
    target_link_libraries(
        cMutexDriverCustomOwnerTest
        cMutexDriverCustomOwner
        GTest::gtest_main
    )
    gtest_discover_tests(cMutexDriverCustomOwnerTest)

    # --- Same tests against MUTEX_BACKEND_ZEPHYR, on a simulated kernel -------
    # There's no Zephyr SDK in a desktop build, so the Zephyr backend's code
    # would otherwise never be compiled or run. unittest/zephyrSim provides a
    # desktop stand-in for the handful of kernel calls the driver uses
    # (k_sem_*, k_current_get, k_is_in_isr -- see zephyrSim/zephyr/kernel.h for
    # what it does and doesn't simulate) and its include folder goes first, so
    # <zephyr/kernel.h> resolves to it. MUTEX_ALLOW_TRY_LOCK_FROM_ISR is on so
    # the ISR path -- the reason this backend uses k_sem -- is the one tested.
    add_library(cMutexDriverZephyrSim STATIC
        source/cMutexDriver.c
        unittest/zephyrSim/zephyrKernelSim.c
    )
    target_include_directories(cMutexDriverZephyrSim
        BEFORE PUBLIC
            unittest/zephyrSim
    )
    target_include_directories(cMutexDriverZephyrSim
        PRIVATE
            include
        PUBLIC
            publicInclude
            ${VERSION_HEADER_DIR}
    )
    target_link_libraries(cMutexDriverZephyrSim
        PUBLIC
            cCommonMacros
            cCommonTypes
    )
    if(NOT WIN32)
        # The POSIX half of the simulation uses pthreads and clock_gettime().
        find_package(Threads REQUIRED)
        target_link_libraries(cMutexDriverZephyrSim PUBLIC Threads::Threads)
        set_source_files_properties(unittest/zephyrSim/zephyrKernelSim.c
            PROPERTIES COMPILE_DEFINITIONS _POSIX_C_SOURCE=200809L)
    endif()
    target_compile_features(cMutexDriverZephyrSim PUBLIC c_std_11)
    target_compile_definitions(cMutexDriverZephyrSim
        PUBLIC
            UNIT_TESTS
            MUTEX_BACKEND=MUTEX_BACKEND_ZEPHYR
            MUTEX_ALLOW_TRY_LOCK_FROM_ISR=DEF_TRUE
    )
    add_dependencies(cMutexDriverZephyrSim GenerateMutexDriverVersion)

    add_executable(
        cMutexDriverZephyrSimTest
        unittest/cMutexDriver_test.cpp
    )
    target_include_directories(cMutexDriverZephyrSimTest
        PRIVATE
            include
        ../../cCommonMacros/include
        ../../cCommonTypes/include
    )
    target_link_libraries(
        cMutexDriverZephyrSimTest
        cMutexDriverZephyrSim
        GTest::gtest_main
    )
    gtest_discover_tests(cMutexDriverZephyrSimTest)
endif()
