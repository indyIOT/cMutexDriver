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

# pthreads isn't linked by default -- only needed (and only available) when
# MUTEX_BACKEND resolves to MUTEX_BACKEND_PTHREAD, i.e. non-Windows, non-Zephyr
# builds. Threads::Threads is a no-op on platforms where it isn't applicable.
if( NOT WIN32 )
    find_package(Threads)
    if( Threads_FOUND )
        target_link_libraries(${MUTEX_DRIVER_LIBRARY_NAME} PUBLIC Threads::Threads)
    endif()
endif()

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
    # tests the "rejected" path. All are PUBLIC so the test sees the same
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
endif()
