cmake_minimum_required(VERSION 3.24)
project(lcms2_cpp LANGUAGES C CXX)

include(FetchContent)
# SOURCE_SUBDIR points nowhere on purpose. Upstream's own project always installs lcms2.h, lcms2.pc and a CMake
# package into the common folders, over a system copy; its only settings that matter here are repeated below.
FetchContent_Declare(lcms2
    GIT_REPOSITORY https://github.com/mm2/Little-CMS.git
    GIT_TAG        lcms2.20 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(lcms2 tl_expected span_lite)

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# Everything in src/ is the MIT core, the same list as in upstream's cmake/Lcms2Library.cmake. The GPL plugins are in
# plugins/ and are never built.
file(GLOB lcms2_sources ${lcms2_SOURCE_DIR}/src/*.c)
add_library(lcms2 STATIC ${lcms2_sources})
target_include_directories(lcms2 PUBLIC
    $<BUILD_INTERFACE:${lcms2_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lcms2_cpp>)
target_link_libraries(lcms2 PUBLIC Threads::Threads)
if(UNIX)
    target_compile_definitions(lcms2 PRIVATE HAVE_GMTIME_R=1) # gmtime() is not thread-safe there
    target_link_libraries(lcms2 PUBLIC m)
endif()
if(NOT MSVC)
    # The interpolation (cmsintrp.c) counts on signed integers that wrap around. C calls that undefined, and upstream
    # silences the check in Clang only; this makes it defined.
    target_compile_options(lcms2 PRIVATE -fwrapv)
endif()
if(CMAKE_C_BYTE_ORDER STREQUAL "BIG_ENDIAN")
    target_compile_definitions(lcms2 PRIVATE WORDS_BIGENDIAN=1)
endif()

add_library(lcms2_cpp INTERFACE)
add_library(lcms2_cpp::lcms2_cpp ALIAS lcms2_cpp) # same name as after find_package
target_include_directories(lcms2_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # lcms2_cpp/ first: our lcms2.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lcms2_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(lcms2_cpp INTERFACE lcms2)
target_compile_features(lcms2_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(lcms2_cpp CONFIG) + lcms2_cpp::lcms2_cpp.
install(FILES include/lcms.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# lcms2.h, the library and the stand-ins in subdirectories, so they never overwrite another package's copy of the
# same files (a system Little CMS installs lcms2.h and liblcms2.a too).
install(FILES ${lcms2_SOURCE_DIR}/include/lcms2.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lcms2_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lcms2_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lcms2_cpp/nonstd)
install(TARGETS lcms2_cpp lcms2 EXPORT lcms2_cpp-targets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/lcms2_cpp)
install(EXPORT lcms2_cpp-targets NAMESPACE lcms2_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lcms2_cpp)
install(FILES cmake/lcms2_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lcms2_cpp)

enable_testing()
add_executable(lcms_test test/lcms_test.cpp)
target_link_libraries(lcms_test PRIVATE lcms2_cpp)
target_compile_definitions(lcms_test PRIVATE LCMS_TESTBED="${lcms2_SOURCE_DIR}/testbed") # real profiles, only read
add_test(NAME lcms_test COMMAND lcms_test)
