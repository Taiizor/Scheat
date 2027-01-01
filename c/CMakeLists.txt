cmake_minimum_required(VERSION 3.16)
project(scheat VERSION 1.5.0 LANGUAGES C DESCRIPTION "Lossless compression that looks inside your files"
        HOMEPAGE_URL "https://github.com/Taiizor/Scheat")

option(SCHEAT_BUILD_CLI "Build the scheat command line tool" ON)
option(SCHEAT_BUILD_TESTS "Build the tests" ON)
option(SCHEAT_BUILD_FUZZERS "Build libFuzzer targets (needs Clang)" OFF)
option(SCHEAT_SANITIZE "Build with address and undefined behaviour sanitizers" OFF)
option(BUILD_SHARED_LIBS "Build a shared library" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)
if(CMAKE_C_FLAGS_RELEASE MATCHES "-O2")
  string(REPLACE "-O2" "-O3" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
endif()

include(GNUInstallDirs)
find_package(Threads REQUIRED)

add_library(scheat
  src/analyse.c src/arm64.c src/bwt.c src/common.c src/deflate.c src/filters.c src/frame.c src/gif.c src/jpeg.c
  src/lz.c src/media.c src/mix.c src/mix_avx2.c src/recompress.c src/sampled.c src/split.c src/thread.c)
add_library(Scheat::scheat ALIAS scheat)
target_include_directories(scheat PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
                                         $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(scheat PRIVATE Threads::Threads)
set_target_properties(scheat PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR} PUBLIC_HEADER include/scheat.h)
if(BUILD_SHARED_LIBS)
  target_compile_definitions(scheat PUBLIC SCHEAT_SHARED PRIVATE SCHEAT_BUILD)
endif()

# Archives must be identical on every platform: the signal predictor relies on
# strict IEEE arithmetic, so floating point contraction has to stay off.
if(MSVC)
  target_compile_options(scheat PRIVATE /W4 /fp:precise /wd4244 /wd4267 /wd4146 /wd4127 /wd4611 /wd4324)
  target_compile_definitions(scheat PRIVATE _CRT_SECURE_NO_WARNINGS)
  if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" AND CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    set_source_files_properties(src/mix_avx2.c PROPERTIES COMPILE_OPTIONS /arch:AVX2) # only used where the processor has it
  endif()
else()
  target_compile_options(scheat PRIVATE -Wall -Wextra -Wshadow -ffp-contract=off)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i.86|x86)$" OR (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 4))
    target_compile_options(scheat PRIVATE -msse2 -mfpmath=sse)
  endif()
endif()
if(SCHEAT_SANITIZE)
  target_compile_options(scheat PUBLIC -g -fsanitize=address,undefined -fno-sanitize-recover=all)
  target_link_options(scheat PUBLIC -fsanitize=address,undefined)
endif()

if(SCHEAT_BUILD_CLI)
  add_executable(scheat-cli cli/main.c cli/os.c cli/tar.c)
  set_target_properties(scheat-cli PROPERTIES OUTPUT_NAME scheat)
  target_link_libraries(scheat-cli PRIVATE scheat)
  if(MSVC)
    target_compile_definitions(scheat-cli PRIVATE _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
    # the static library and the program would both write scheat.pdb/.ilk
    set_target_properties(scheat-cli PROPERTIES PDB_NAME scheat-cli)
  endif()
  if(WIN32)
    target_link_libraries(scheat-cli PRIVATE shell32)
  endif()
  install(TARGETS scheat-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

install(TARGETS scheat EXPORT scheat-targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT scheat-targets NAMESPACE Scheat:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/scheat)
include(CMakePackageConfigHelpers)
configure_package_config_file(cmake/scheat-config.cmake.in scheat-config.cmake INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/scheat)
write_basic_package_version_file(scheat-config-version.cmake COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/scheat-config.cmake ${CMAKE_CURRENT_BINARY_DIR}/scheat-config-version.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/scheat)
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}" OR IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
  set(SCHEAT_PC_PREFIX "${CMAKE_INSTALL_PREFIX}")
  set(SCHEAT_PC_LIBDIR "${CMAKE_INSTALL_FULL_LIBDIR}")
  set(SCHEAT_PC_INCLUDEDIR "${CMAKE_INSTALL_FULL_INCLUDEDIR}")
else() # relative to the file itself, so that the directory can be moved
  string(REGEX REPLACE "[^/]+" ".." up "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
  set(SCHEAT_PC_PREFIX "\${pcfiledir}/${up}")
  set(SCHEAT_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
  set(SCHEAT_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()
configure_file(cmake/scheat.pc.in scheat.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/scheat.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

if(SCHEAT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
if(SCHEAT_BUILD_FUZZERS)
  add_subdirectory(fuzz)
endif()
