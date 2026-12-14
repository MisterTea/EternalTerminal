cmake_minimum_required(VERSION 3.16.3)

# Prevent conda/miniconda compilers from being used
# This must happen before the project() command to ensure system compilers are used
if(DEFINED ENV{CONDA_PREFIX})
  message(STATUS "Conda environment detected at: $ENV{CONDA_PREFIX}")
  message(STATUS "Forcing use of system compilers instead of conda compilers")

  # If compilers are already cached with conda paths, clear them
  if(DEFINED CMAKE_C_COMPILER AND CMAKE_C_COMPILER MATCHES "conda|miniconda")
    message(STATUS "Clearing cached conda C compiler: ${CMAKE_C_COMPILER}")
    unset(CMAKE_C_COMPILER CACHE)
  endif()
  if(DEFINED CMAKE_CXX_COMPILER AND CMAKE_CXX_COMPILER MATCHES "conda|miniconda")
    message(STATUS "Clearing cached conda C++ compiler: ${CMAKE_CXX_COMPILER}")
    unset(CMAKE_CXX_COMPILER CACHE)
  endif()

  # Find and set system compilers (will be used by project() command)
  find_program(SYSTEM_C_COMPILER NAMES gcc cc PATHS /usr/bin /bin NO_DEFAULT_PATH REQUIRED)
  find_program(SYSTEM_CXX_COMPILER NAMES g++ c++ PATHS /usr/bin /bin NO_DEFAULT_PATH REQUIRED)

  set(CMAKE_C_COMPILER "${SYSTEM_C_COMPILER}" CACHE FILEPATH "C compiler" FORCE)
  set(CMAKE_CXX_COMPILER "${SYSTEM_CXX_COMPILER}" CACHE FILEPATH "C++ compiler" FORCE)

  message(STATUS "Using C compiler: ${CMAKE_C_COMPILER}")
  message(STATUS "Using C++ compiler: ${CMAKE_CXX_COMPILER}")

  # Unset conda environment variables to prevent them from affecting the build
  unset(ENV{CC})
  unset(ENV{CXX})
  unset(ENV{CFLAGS})
  unset(ENV{CXXFLAGS})
  unset(ENV{LDFLAGS})
  unset(ENV{AR})
  unset(ENV{RANLIB})
  unset(ENV{NM})
endif()

set(EXTERNAL_DIR "${CMAKE_SOURCE_DIR}/external")

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(APPLE)
  if(NOT CMAKE_OSX_SYSROOT)
    set(CMAKE_OSX_SYSROOT "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk")
  endif()
endif()

if(DISABLE_VCPKG)
else()
  # Enable vcpkg
  set(CMAKE_TOOLCHAIN_FILE
    "${EXTERNAL_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake")
  set(VCPKG_INSTALL_OPTIONS "--allow-unsupported")

  # Set the triplet
  if(WIN32)
    set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "VCPKG Triplet")
    set(protobuf_MSVC_STATIC_RUNTIME ON)
  elseif(APPLE)
    execute_process(
      COMMAND uname -m
      COMMAND tr -d '\n'
      OUTPUT_VARIABLE VCPKG_ARCHITECTURE)
    message(STATUS "Architecture: ${VCPKG_ARCHITECTURE}")

    if(${VCPKG_ARCHITECTURE} STREQUAL "arm64") # Apple Silicon
      set(VCPKG_TARGET_TRIPLET "arm64-osx" CACHE STRING "VCPKG Triplet")
    else()
      set(VCPKG_TARGET_TRIPLET "x64-osx" CACHE STRING "VCPKG Triplet")
    endif()
  else()
    execute_process(
      COMMAND uname -m
      COMMAND tr -d '\n'
      OUTPUT_VARIABLE VCPKG_ARCHITECTURE)
    message(STATUS "Architecture: ${VCPKG_ARCHITECTURE}")

    if(${VCPKG_ARCHITECTURE} STREQUAL "x86_64")
      set(VCPKG_TARGET_TRIPLET "x64-linux" CACHE STRING "VCPKG Triplet")
    elseif(${VCPKG_ARCHITECTURE} STREQUAL "x86_86")
      set(VCPKG_TARGET_TRIPLET "x86-linux" CACHE STRING "VCPKG Triplet")
    elseif(${VCPKG_ARCHITECTURE} STREQUAL "aarch64")
      set(VCPKG_TARGET_TRIPLET "arm64-linux" CACHE STRING "VCPKG Triplet")
    elseif(${VCPKG_ARCHITECTURE} STREQUAL "arm64")
      set(VCPKG_TARGET_TRIPLET "arm64-linux" CACHE STRING "VCPKG Triplet")
    elseif(${VCPKG_ARCHITECTURE} MATCHES "arm.*")
      set(VCPKG_TARGET_TRIPLET "arm-linux" CACHE STRING "VCPKG Triplet")
    else()
      set(VCPKG_TARGET_TRIPLET "${VCPKG_ARCHITECTURE}-linux" CACHE STRING "VCPKG Triplet")
    endif()
  endif()

  # Make BoostConfig.cmake able to check its inputs
  cmake_policy(SET CMP0057 NEW)

  # Honor the visibility properties for all target types, including
  # object libraries and static libraries.
  cmake_policy(SET CMP0063 NEW)

  # Don't ignore <PackageName>_ROOT variables
  cmake_policy(SET CMP0074 NEW)

  set(Protobuf_USE_STATIC_LIBS ON)
endif()

message(STATUS "VCPKG TRIPLET: ${VCPKG_TARGET_TRIPLET}")

# vcpkg reads vcpkg.json before CMake runs, so that file owns the version.
file(READ "${CMAKE_SOURCE_DIR}/vcpkg.json" _vcpkg_manifest)
string(REGEX MATCH "\"version-string\"[ \t]*:[ \t]*\"([^\"]+)\"" _vcpkg_version_match "${_vcpkg_manifest}")
if(NOT CMAKE_MATCH_1)
  message(FATAL_ERROR "Could not read version-string from vcpkg.json")
endif()
set(ET_VCPKG_VERSION "${CMAKE_MATCH_1}")

project(EternalTCP VERSION ${ET_VCPKG_VERSION} LANGUAGES C CXX)

include(CMakeFindDependencyMacro)

option(BUILD_TESTING "Build tests" ON)

# Add cmake script directory.
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
set(CMAKE_MODULE_PATH "${EXTERNAL_DIR}/sanitizers-cmake/cmake" ${CMAKE_MODULE_PATH})

# Do not install httplib files
set(HTTPLIB_INSTALL OFF)
set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF)

# Required packages
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)
# sanitizers-cmake otherwise only warns and continues without instrumentation.
set(ET_MSAN_REQUESTED "${SANITIZE_MEMORY}")
if(ET_MSAN_REQUESTED AND (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
    NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang"))
  message(FATAL_ERROR "MemorySanitizer requires Clang on Linux; this configuration would run without MSan")
endif()
find_package(Sanitizers REQUIRED)
if(ET_MSAN_REQUESTED AND (NOT SANITIZE_MEMORY OR NOT MSan_Clang_FLAGS))
  message(FATAL_ERROR "MemorySanitizer was requested but its compiler flags are unavailable")
endif()
find_package(Threads REQUIRED)
find_package(sodium REQUIRED)
find_package(Protobuf REQUIRED)
include(CheckIncludeFile)
check_include_file("execinfo.h" HAVE_EXECINFO_H)
if(NOT HAVE_EXECINFO_H AND NOT WIN32 AND NOT ANDROID)
  find_package(Unwind REQUIRED)
else()
  find_package(Unwind)
endif()

if(DISABLE_VCPKG)
  if(BUILD_TESTING)
    add_subdirectory(${EXTERNAL_DIR}/Catch2)
  endif()
  add_subdirectory(${EXTERNAL_DIR}/cxxopts)
  add_subdirectory(${EXTERNAL_DIR}/cpp-httplib)
  add_subdirectory(${EXTERNAL_DIR}/json)
  include_directories(
    SYSTEM ${EXTERNAL_DIR}/cpp-httplib
  )
  include_directories(
    ${EXTERNAL_DIR}/simpleini
    ${EXTERNAL_DIR}/json/include
    ${EXTERNAL_DIR}/cxxopts/include
  )
else()
  if(BUILD_TESTING)
    find_package(Catch2 CONFIG REQUIRED)
  endif()
  find_package(httplib CONFIG REQUIRED)
  find_package(cxxopts CONFIG REQUIRED)
  find_package(nlohmann_json CONFIG REQUIRED)
  find_path(SIMPLEINI_INCLUDE_DIRS "SimpleIni.h")
endif()

# Optional packages
find_package(UTempter)

if(LINUX)
  find_package(SELinux)
endif()

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  # Compile translation units concurrently in Visual Studio and MSBuild builds.
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/MP> $<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
  # The bundled ThreadPool submodule still uses std::result_of, which the
  # MSVC standard library hides in C++20 unless compatibility is requested.
  add_compile_definitions(_HAS_DEPRECATED_RESULT_OF=1)
endif()

# Using FreeBSD?
if(CMAKE_SYSTEM_NAME MATCHES "FreeBSD")
  set(FREEBSD TRUE)
endif(CMAKE_SYSTEM_NAME MATCHES "FreeBSD")

# Using NetBSD?
if(CMAKE_SYSTEM_NAME MATCHES "NetBSD")
  set(NETBSD TRUE)
endif(CMAKE_SYSTEM_NAME MATCHES "NetBSD")

option(DISABLE_SENTRY "Disable Sentry crash logging" OFF)
option(DISABLE_TELEMETRY "Disable all crash logging" OFF)

IF(APPLE)
  # Proxy test for Mojave? (Clang that doesn't have std::filesystem)
  IF(CMAKE_HOST_SYSTEM_VERSION VERSION_LESS "19.0.0")
    # So use Boost's version
    find_package(Boost 1.76 COMPONENTS filesystem REQUIRED)
  ENDIF()
ENDIF(APPLE)

if(FREEBSD OR NETBSD OR DISABLE_SENTRY OR DISABLE_TELEMETRY)
  # Sentry doesn't work on BSD
else()
  # Enable sentry
  set(USE_SENTRY TRUE)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DUSE_SENTRY")
endif()

if(DISABLE_TELEMETRY)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DNO_TELEMETRY")
endif()

if(USE_SENTRY)
  if(DISABLE_VCPKG)
    set(SENTRY_BUILD_RUNTIMESTATIC ON)
    set(BUILD_SHARED_LIBS OFF)
    add_subdirectory("${EXTERNAL_DIR}/sentry-native")
    include_directories(
      ${EXTERNAL_DIR}/sentry-native/include
    )
  else()
    find_package(sentry CONFIG REQUIRED)
  endif()
endif()

option(CODE_COVERAGE "Enable code coverage" OFF)
option(FUZZING "Enable builds for fuzz testing" OFF)
option(DISABLE_CRASH_LOG "Disable installing easylogging crash handler" OFF)
option(INSTALL_BASH_COMPLETION "Install bash completion script" ON)
option(INSTALL_ZSH_COMPLETION "Install zsh completion script" ON)
option(UTEMPTER_DLOPEN "Load libutempter at run time when installed instead of linking it" OFF)

add_definitions(-DET_VERSION="${PROJECT_VERSION}")

# For easylogging, disable default log file, enable crash log, ensure thread
# safe, and catch c++ exceptions
set(CMAKE_CXX_FLAGS
  "${CMAKE_CXX_FLAGS} -DELPP_NO_DEFAULT_LOG_FILE -DELPP_FEATURE_CRASH_LOG -DELPP_THREAD_SAFE -DELPP_STRICT_PERMISSIONS -DSENTRY_BUILD_STATIC"
)

IF(WIN32)
  SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DSODIUM_STATIC")
ENDIF(WIN32)

if(CODE_COVERAGE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # CODE_COVERAGE define lets forked children flush gcov before _exit.
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g --coverage -DCODE_COVERAGE")
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -g --coverage -DCODE_COVERAGE")
endif(CODE_COVERAGE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

if(DISABLE_CRASH_LOG)
  set(CMAKE_CXX_FLAGS
    "${CMAKE_CXX_FLAGS} -DELPP_DISABLE_DEFAULT_CRASH_HANDLING")
endif(DISABLE_CRASH_LOG)

if(UNIX)
  # Enable debug info
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -ggdb3")
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -g -ggdb3")
endif()

# Enable C++20
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(APPLE OR FREEBSD)
  # The bundled ThreadPool submodule still uses std::result_of. libc++ hides that
  # C++17 type trait in C++20 unless this compatibility switch is enabled.
  add_compile_definitions(_LIBCPP_ENABLE_CXX20_REMOVED_TYPE_TRAITS)
endif()

# Enable compile commands export for vscode
add_definitions(-DCMAKE_EXPORT_COMPILE_COMMANDS=ON)

if(WIN32)
  # Enable unicode
  add_definitions(-DUNICODE)
  add_definitions(-D_UNICODE)
endif()

set(PROTOBUF_LIBS protobuf::libprotobuf)

if(NOT TARGET protobuf::protoc)
  if(Protobuf_PROTOC_EXECUTABLE)
    add_executable(protobuf::protoc IMPORTED)
    set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION "${Protobuf_PROTOC_EXECUTABLE}")
  elseif(PROTOBUF_PROTOC_EXECUTABLE)
    add_executable(protobuf::protoc IMPORTED)
    set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION "${PROTOBUF_PROTOC_EXECUTABLE}")
  endif()
endif()

if(Protobuf_VERSION VERSION_GREATER_EQUAL 4)
  find_package(absl REQUIRED)
  find_package(utf8_range CONFIG REQUIRED)

  set(PROTOBUF_LIBS ${PROTOBUF_LIBS} absl::log_internal_check_op utf8_range::utf8_validity utf8_range::utf8_range)
endif()

if(SELINUX_FOUND)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DWITH_SELINUX")
else()
  set(SELINUX_INCLUDE_DIR "")
  set(SELINUX_LIBRARIES "")
endif()

if(UTEMPTER_DLOPEN)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DWITH_UTEMPTER -DUTEMPTER_DLOPEN")
  set(UTEMPTER_INCLUDE_DIR "")
  set(UTEMPTER_LIBRARIES ${CMAKE_DL_LIBS})
elseif(UTEMPTER_FOUND)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -DWITH_UTEMPTER")
else()
  set(UTEMPTER_INCLUDE_DIR "")
  set(UTEMPTER_LIBRARIES "")
endif()

if(NOT Boost_FOUND)
  set(Boost_INCLUDE_DIR "")
  set(Boost_LIBRARIES "")
endif()

IF(NOT APPLE AND NOT WIN32)
  # Hardening: prevent executable stack (fixes RPM/ELF check for Issue #677)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,-z,noexecstack")
  set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,-z,noexecstack")

  if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    SET(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install prefix" FORCE)
  endif()
ENDIF()

protobuf_generate_cpp(ET_SRCS ET_HDRS proto/ET.proto)
set_source_files_properties(${ET_SRCS} ${ET_HDRS} PROPERTIES GENERATED TRUE)
protobuf_generate_cpp(ETERMINAL_SRCS ETERMINAL_HDRS proto/ETerminal.proto)
set_source_files_properties(${ETERMINAL_SRCS} ${ETERMINAL_HDRS}
  PROPERTIES GENERATED TRUE)
add_custom_target(generated-code DEPENDS ${ET_SRCS} ${ET_HDRS}
  ${ETERMINAL_SRCS} ${ETERMINAL_HDRS})

if(ANDROID)
  set(CORE_LIBRARIES OpenSSL::SSL ZLIB::ZLIB util)
elseif(FREEBSD)
  set(CORE_LIBRARIES OpenSSL::SSL ZLIB::ZLIB util execinfo)
elseif(NETBSD)
  set(CORE_LIBRARIES OpenSSL::SSL ZLIB::ZLIB util resolv
    execinfo)
elseif(WIN32)
  set(CORE_LIBRARIES OpenSSL::SSL ZLIB::ZLIB Ws2_32 Shlwapi
    dbghelp)
elseif(APPLE)
  find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
  find_library(SECURITY_FRAMEWORK Security REQUIRED)
  set(CORE_LIBRARIES OpenSSL::SSL ZLIB::ZLIB util resolv
    ${COREFOUNDATION_FRAMEWORK} ${SECURITY_FRAMEWORK})
else()
  set(CORE_LIBRARIES
    httplib::httplib
    cxxopts::cxxopts
    nlohmann_json::nlohmann_json
    OpenSSL::SSL
    OpenSSL::Crypto
    ZLIB::ZLIB
    util
    resolv
    atomic
  )
  # stdc++fs was a separate library for <filesystem> in GCC 8 and earlier.
  # Starting with GCC 9, filesystem support is part of libstdc++ proper, and
  # the separate -lstdc++fs was removed entirely in GCC 15.
  # Only link it if the compiler still ships it.
  include(CheckLibraryExists)
  check_library_exists(stdc++fs "" "" HAVE_STDCXXFS)
  if(HAVE_STDCXXFS)
    list(APPEND CORE_LIBRARIES stdc++fs)
  endif()
  # httplib resolves names with getaddrinfo_a, which glibc kept in libanl until
  # 2.34 merged it into libc. httplib's target does not link libanl itself.
  include(CheckFunctionExists)
  check_function_exists(getaddrinfo_a HAVE_GETADDRINFO_A_IN_LIBC)
  if(NOT HAVE_GETADDRINFO_A_IN_LIBC)
    check_library_exists(anl getaddrinfo_a "" HAVE_LIBANL)
    if(HAVE_LIBANL)
      list(APPEND CORE_LIBRARIES anl)
    endif()
  endif()
endif()

IF(Unwind_FOUND)
  list(INSERT CORE_LIBRARIES 0 unwind::unwind)
ENDIF()

IF(USE_SENTRY)
  list(INSERT CORE_LIBRARIES 0 sentry::sentry)
ENDIF()

# Ubuntu's libunwind exports the GCC exception ABI. If it is earlier in
# DT_NEEDED than libgcc_s, thrown exceptions are unwound by libunwind and
# segfault (issue 903). Keep libgcc_s first; stack traces still use unw_*.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(INSERT CORE_LIBRARIES 0
    "-Wl,--push-state,--no-as-needed" gcc_s "-Wl,--pop-state")
endif()

# GCC 13 ships a private libstdc++.so.6 that predates CXXABI_1.3.15.
# Ubuntu 26's libprotobuf.so references that symbol, and the linker stops
# at the compiler's copy, so the link fails unless the system libstdc++
# (from a newer GCC) is also on the link line.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libstdc++.so
    OUTPUT_VARIABLE ET_COMPILER_LIBSTDCXX
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -print-multiarch
    OUTPUT_VARIABLE ET_CXX_MULTIARCH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  set(ET_SYSTEM_LIBSTDCXX "")
  foreach(_et_stdcxx_dir /usr/lib/${ET_CXX_MULTIARCH} /usr/lib64 /usr/lib)
    if(EXISTS "${_et_stdcxx_dir}/libstdc++.so.6")
      set(ET_SYSTEM_LIBSTDCXX "${_et_stdcxx_dir}/libstdc++.so.6")
      break()
    endif()
  endforeach()
  if(ET_COMPILER_LIBSTDCXX AND ET_SYSTEM_LIBSTDCXX
     AND NOT ET_COMPILER_LIBSTDCXX STREQUAL ET_SYSTEM_LIBSTDCXX)
    execute_process(
      COMMAND nm -D "${ET_COMPILER_LIBSTDCXX}"
      OUTPUT_VARIABLE ET_COMPILER_LIBSTDCXX_SYMS
      ERROR_QUIET)
    execute_process(
      COMMAND nm -D "${ET_SYSTEM_LIBSTDCXX}"
      OUTPUT_VARIABLE ET_SYSTEM_LIBSTDCXX_SYMS
      ERROR_QUIET)
    if(NOT ET_COMPILER_LIBSTDCXX_SYMS MATCHES "__cxa_call_terminate"
       AND ET_SYSTEM_LIBSTDCXX_SYMS MATCHES "__cxa_call_terminate")
      message(STATUS
        "Linking ${ET_SYSTEM_LIBSTDCXX}; ${ET_COMPILER_LIBSTDCXX} lacks CXXABI_1.3.15")
      list(APPEND CORE_LIBRARIES "${ET_SYSTEM_LIBSTDCXX}")
    endif()
  endif()
endif()

macro(ET_WARNINGS_AS_ERRORS TARGET_NAME)
  if(MSVC)
    target_compile_options(${TARGET_NAME} PRIVATE /WX)
  else()
    target_compile_options(${TARGET_NAME} PRIVATE -Werror)
  endif()
endmacro()

macro(DECORATE_TARGET TARGET_NAME)
  add_sanitizers(${TARGET_NAME})
  target_precompile_headers(${TARGET_NAME} PUBLIC "src/base/Headers.hpp")
  et_warnings_as_errors(${TARGET_NAME})
endmacro()

macro(DECORATE_FUZZER TARGET_NAME)
  add_sanitizers(${TARGET_NAME})
  et_warnings_as_errors(${TARGET_NAME})

  if(FUZZING)
    # ASAN must also be enabled to build fuzzers.
    if(NOT SANITIZE_ADDRESS)
      message(FATAL_ERROR "Fuzzing requires SANITIZE_ADDRESS=ON to detect memory errors.")
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      set_property(TARGET ${TARGET_NAME} APPEND_STRING
        PROPERTY COMPILE_FLAGS " -fsanitize=fuzzer")
      set_property(TARGET ${TARGET_NAME} APPEND_STRING
        PROPERTY LINK_FLAGS " -fsanitize=fuzzer")
    else()
      message(FATAL_ERROR "Currently fuzzing is only supported with Clang.")
    endif()
  endif()
endmacro()

# Third-party headers stay system includes so their warnings are not errors.
include_directories(SYSTEM
  ${EXTERNAL_DIR}/easyloggingpp/src
  ${EXTERNAL_DIR}/PlatformFolders
  ${EXTERNAL_DIR}/sole
  ${EXTERNAL_DIR}/base64
  ${PROTOBUF_INCLUDE_DIRS}
  ${CURSES_INCLUDE_DIR}
  ${sodium_INCLUDE_DIR}
  ${SELINUX_INCLUDE_DIR}
  ${UTEMPTER_INCLUDE_DIR}
  ${Boost_INCLUDE_DIR}
  ${OPENSSL_INCLUDE_DIR}
  ${SIMPLEINI_INCLUDE_DIRS}
)
include_directories(
  src/base
  src/terminal
  src/terminal/forwarding
  src/htm
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}
)

if(NOT ANDROID)
  include_directories(SYSTEM ${EXTERNAL_DIR}/UniversalStacktrace/ust)
endif()

if(WIN32)
  set(BASE_PLATFORM_SRCS
    src/base/DaemonCreatorWindows.cpp
    src/base/FdPollerWindows.cpp
    src/base/PipeSocketHandlerWindows.cpp
    src/base/PlatformUtilsWindows.cpp
    src/base/RawSocketUtilsWindows.cpp
    src/base/UnixSocketHandlerWindows.cpp
    src/base/TcpSocketHandlerWindows.cpp
    src/base/PollSetWindows.cpp
    src/base/SubprocessUtilsWindows.cpp
    src/base/UserSocketOpsWindows.cpp)
else()
  if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    set(BASE_FD_POLLER_SRC src/base/FdPollerLinux.cpp)
  else()
    set(BASE_FD_POLLER_SRC src/base/FdPollerKqueue.cpp)
  endif()
  set(BASE_PLATFORM_SRCS
    src/base/DaemonCreatorUnix.cpp
    src/base/SecureFileUnix.cpp
    ${BASE_FD_POLLER_SRC}
    src/base/PipeSocketHandlerUnix.cpp
    src/base/PlatformUtilsUnix.cpp
    src/base/RawSocketUtilsUnix.cpp
    src/base/UnixSocketHandlerUnix.cpp
    src/base/TcpSocketHandlerUnix.cpp
    src/base/PollSetUnix.cpp
    src/base/SubprocessUtilsUnix.cpp
    src/base/UserSocketOpsUnix.cpp)
endif()

add_library(
  et-lib STATIC

  ${EXTERNAL_DIR}/easyloggingpp/src/easylogging++.h
  ${EXTERNAL_DIR}/easyloggingpp/src/easylogging++.cc
  ${EXTERNAL_DIR}/PlatformFolders/sago/platform_folders.cpp

  src/base/BackedReader.hpp
  src/base/BackedReader.cpp
  src/base/BackedWriter.hpp
  src/base/BackedWriter.cpp
  src/base/ClientConnection.hpp
  src/base/ClientConnection.cpp
  src/base/Connection.hpp
  src/base/Connection.cpp
  src/base/CryptoHandler.hpp
  src/base/CryptoHandler.cpp
  src/base/FdPoller.hpp
  src/base/FdPoller.cpp
  src/base/ServerClientConnection.hpp
  src/base/ServerClientConnection.cpp
  src/base/ServerConnection.hpp
  src/base/ServerConnection.cpp
  src/base/SocketHandler.hpp
  src/base/SocketHandler.cpp
  src/base/PipeSocketHandler.hpp
  src/base/PipeSocketHandler.cpp
  src/base/PlatformUtils.hpp
  src/base/PollSet.hpp
  src/base/PollSet.cpp
  src/base/UserSocketOps.hpp
  src/base/TcpSocketHandler.hpp
  src/base/TcpSocketHandler.cpp
  src/base/UnixSocketHandler.hpp
  src/base/UnixSocketHandler.cpp
  src/base/LogHandler.hpp
  src/base/LogHandler.cpp
  src/base/DaemonCreator.hpp
  src/base/RawSocketUtils.hpp
  src/base/RawSocketUtils.cpp
  src/base/WinsockContext.hpp
  src/base/SubprocessUtils.hpp
  src/base/TunnelUtils.hpp
  src/base/TunnelUtils.cpp
  src/base/SocksUtils.hpp
  src/base/SocksUtils.cpp
  src/base/WriteBuffer.hpp
  src/base/TmuxCcFilter.hpp
  ${BASE_PLATFORM_SRCS}

  ${ET_HDRS}
  ${ET_SRCS}
)
add_dependencies(et-lib generated-code)
decorate_target(et-lib)
# Vendored sources ship in et-lib. Their diagnostics are not ours, so they
# must not fail the build under -Werror / /WX.
set_source_files_properties(
  ${EXTERNAL_DIR}/easyloggingpp/src/easylogging++.cc
  ${EXTERNAL_DIR}/PlatformFolders/sago/platform_folders.cpp
  PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/WX-,-Wno-error>")

if(WIN32)
  set(TERMINAL_PLATFORM_SRCS
    src/terminal/forwarding/SshAgentSessionBindWindows.cpp
    src/terminal/ConsoleWindows.cpp
    src/terminal/PseudoTerminalConsoleWindows.cpp
    src/terminal/ServerFifoPathWindows.cpp
    src/terminal/SessionStoreWindows.cpp
    src/terminal/UserTerminalHandlerWindows.cpp)
else()
  set(TERMINAL_PLATFORM_SRCS
    src/terminal/ConsoleUnix.cpp
    src/terminal/PseudoTerminalConsoleUnix.cpp
    src/terminal/ServerFifoPathUnix.cpp
    src/terminal/SessionStoreUnix.cpp
    src/terminal/UserTerminalHandlerUnix.cpp)
endif()

add_library(
  TerminalCommon STATIC
  src/terminal/forwarding/PortForwardHandler.hpp
  src/terminal/forwarding/PortForwardHandler.cpp
  src/terminal/forwarding/TerminalSocket.cpp
  src/terminal/forwarding/ForwardSourceHandler.hpp
  src/terminal/forwarding/ForwardSourceHandler.cpp
  src/terminal/forwarding/ForwardDestinationHandler.hpp
  src/terminal/forwarding/ForwardDestinationHandler.cpp
  src/terminal/forwarding/SshAgentSessionBind.hpp
  src/terminal/forwarding/SshAgentSessionBind.cpp
  src/terminal/TerminalServer.hpp
  src/terminal/TerminalServer.cpp
  src/terminal/JumphostPending.hpp
  src/terminal/TerminalInterruptDrain.hpp
  src/terminal/UserTerminalRouter.hpp
  src/terminal/UserTerminalRouter.cpp
  src/terminal/BinaryStdioConsole.hpp
  src/terminal/Console.hpp
  src/terminal/PseudoTerminalConsole.hpp
  src/terminal/StdioConsole.hpp
  src/terminal/TerminalClient.hpp
  src/terminal/TerminalClient.cpp
  src/terminal/MuxProtocol.hpp
  src/terminal/MuxProtocol.cpp
  src/terminal/MuxMaster.hpp
  src/terminal/MuxMaster.cpp
  src/terminal/MuxClient.hpp
  src/terminal/MuxClient.cpp
  src/terminal/TitleParser.hpp
  src/terminal/TitleParser.cpp
  src/terminal/ControlConsole.hpp
  src/terminal/ControlConsole.cpp
  src/terminal/ControlListener.hpp
  src/terminal/ControlListener.cpp
  src/terminal/ControlProtocol.hpp
  src/terminal/ControlPaths.hpp
  src/terminal/RunGuard.hpp
  src/terminal/SessionScrollback.hpp
  src/terminal/SessionTombstone.hpp
  src/terminal/SessionTranscript.hpp
  src/terminal/ServerFifoPath.hpp
  src/terminal/SshSetupHandler.hpp
  src/terminal/SshSetupHandler.cpp
  src/terminal/UserTerminalHandler.hpp
  src/terminal/SessionStore.hpp
  src/terminal/SessionStore.cpp
  src/terminal/SessionStorePlatform.hpp
  src/terminal/UserJumphostHandler.hpp
  src/terminal/UserJumphostHandler.cpp
  src/terminal/TelemetryService.hpp
  src/terminal/TelemetryService.cpp
  src/terminal/TerminalClientMain.hpp
  src/terminal/TerminalClientMain.cpp
  src/terminal/TerminalMain.hpp
  src/terminal/TerminalMain.cpp
  src/terminal/TerminalServerMain.hpp
  src/terminal/TerminalServerMain.cpp
  ${TERMINAL_PLATFORM_SRCS}
  ${ETERMINAL_SRCS}
  ${ETERMINAL_HDRS})
add_dependencies(TerminalCommon generated-code et-lib)
decorate_target(TerminalCommon)

if(WIN32)
  target_link_libraries(TerminalCommon PUBLIC advapi32)
endif()

add_executable(et src/terminal/TerminalClientMainEntry.cpp)
target_link_libraries(
  et
  LINK_PUBLIC
  TerminalCommon
  et-lib
  ${CMAKE_THREAD_LIBS_INIT}
  ${PROTOBUF_LIBS}
  ${sodium_LIBRARY_RELEASE}
  ${UTEMPTER_LIBRARIES}
  ${Boost_LIBRARIES}
  ${CORE_LIBRARIES})
add_dependencies(et generated-code et-lib)
decorate_target(et)

# Neovim's C99 libvterm (MIT), used for capture-pane / list-panes screen state.
# Windows ConPTY already emits VT; this library consumes that stream on all OSes.
add_library(libvterm STATIC
  ${EXTERNAL_DIR}/libvterm/src/encoding.c
  ${EXTERNAL_DIR}/libvterm/src/keyboard.c
  ${EXTERNAL_DIR}/libvterm/src/mouse.c
  ${EXTERNAL_DIR}/libvterm/src/parser.c
  ${EXTERNAL_DIR}/libvterm/src/pen.c
  ${EXTERNAL_DIR}/libvterm/src/screen.c
  ${EXTERNAL_DIR}/libvterm/src/state.c
  ${EXTERNAL_DIR}/libvterm/src/unicode.c
  ${EXTERNAL_DIR}/libvterm/src/vterm.c
)
set_target_properties(libvterm PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
)
target_include_directories(libvterm PUBLIC
  ${EXTERNAL_DIR}/libvterm/include
)
target_include_directories(libvterm PRIVATE
  ${EXTERNAL_DIR}/libvterm/src
)
if(MSVC)
  target_compile_options(libvterm PRIVATE /W0)
else()
  target_compile_options(libvterm PRIVATE -w)
endif()
if(CODE_COVERAGE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # Vendored C is stripped from reports; skip instrumentation so gcov .gcda
  # files from libvterm do not serialize parallel ctest.
  target_compile_options(libvterm PRIVATE -fno-profile-arcs -fno-test-coverage)
endif()

if(WIN32)
  set(HTM_PLATFORM_SRCS
    src/htm/HtmClientWindows.cpp
    src/htm/HtmServerWindows.cpp
    src/htm/TerminalHandlerWindows.cpp)
else()
  set(HTM_PLATFORM_SRCS
    src/htm/HtmClientUnix.cpp
    src/htm/HtmServerUnix.cpp
    src/htm/TerminalHandlerUnix.cpp)
endif()

add_library(
  HtmCommon STATIC
  ${HTM_PLATFORM_SRCS}
  src/htm/TerminalHandler.cpp
  src/htm/MultiplexerState.cpp
  src/htm/IpcPairClient.cpp
  src/htm/IpcPairEndpoint.cpp
  src/htm/IpcPairServer.cpp
  src/htm/HtmClient.cpp
  src/htm/HtmServer.cpp
  src/htm/ControlMode.cpp
  src/htm/ControlCommands.cpp
  src/htm/PaneScreen.cpp
)
add_dependencies(HtmCommon generated-code et-lib)
target_link_libraries(HtmCommon PUBLIC libvterm)
decorate_target(HtmCommon)

if(WIN32)
  set(HTM_CLIENT_PLATFORM_SRC src/htm/HtmClientPlatformWindows.cpp)
else()
  set(HTM_CLIENT_PLATFORM_SRC src/htm/HtmClientPlatformUnix.cpp)
endif()
add_executable(htm src/htm/HtmClientMain.cpp ${HTM_CLIENT_PLATFORM_SRC})
target_link_libraries(
  htm
  LINK_PUBLIC
  HtmCommon
  TerminalCommon
  et-lib
  ${CMAKE_THREAD_LIBS_INIT}
  ${PROTOBUF_LIBS}
  ${sodium_LIBRARY_RELEASE}
  ${SELINUX_LIBRARIES}
  ${UTEMPTER_LIBRARIES}
  ${Boost_LIBRARIES}
  ${CORE_LIBRARIES})
add_dependencies(htm generated-code et-lib TerminalCommon)
decorate_target(htm)

add_executable(htmd src/htm/HtmServerMain.cpp)
target_link_libraries(
  htmd
  LINK_PUBLIC
  HtmCommon
  et-lib
  ${CMAKE_THREAD_LIBS_INIT}
  ${PROTOBUF_LIBS}
  ${sodium_LIBRARY_RELEASE}
  ${SELINUX_LIBRARIES}
  ${UTEMPTER_LIBRARIES}
  ${Boost_LIBRARIES}
  ${CORE_LIBRARIES})
decorate_target(htmd)

if(WIN32)
  add_executable(etserver src/terminal/TerminalServerMainEntry.cpp)
  target_link_libraries(
    etserver
    LINK_PUBLIC
    TerminalCommon
    et-lib
    ${CMAKE_THREAD_LIBS_INIT}
    ${PROTOBUF_LIBS}
    ${sodium_LIBRARY_RELEASE}
    ${Boost_LIBRARIES}
    ${CORE_LIBRARIES})
  add_dependencies(etserver generated-code et-lib)
  decorate_target(etserver)

  add_executable(etterminal src/terminal/TerminalMainEntry.cpp)
  target_link_libraries(
    etterminal
    LINK_PUBLIC
    TerminalCommon
    et-lib
    ${CMAKE_THREAD_LIBS_INIT}
    ${PROTOBUF_LIBS}
    ${sodium_LIBRARY_RELEASE}
    ${Boost_LIBRARIES}
    ${CORE_LIBRARIES})
  add_dependencies(etterminal generated-code et-lib)
  decorate_target(etterminal)

  install(
    TARGETS et htm htmd etserver etterminal
    DESTINATION "bin"
    COMPONENT client)
  install(
    PROGRAMS scripts/et1 scripts/et1.cmd
    DESTINATION "bin"
    COMPONENT client)
  set(CPACK_COMPONENTS_ALL client)
  set(CPACK_COMPONENT_CLIENT_DISPLAY_NAME "Eternal Terminal Client")

  include(CTest)
  if(BUILD_TESTING)
    enable_testing()
    include(Catch)

    file(GLOB WINDOWS_TEST_SRCS CONFIGURE_DEPENDS
      ${CMAKE_CURRENT_SOURCE_DIR}/test/*Test.cpp
      ${CMAKE_CURRENT_SOURCE_DIR}/test/integration_tests/*Test.cpp
      ${CMAKE_CURRENT_SOURCE_DIR}/test/unit_tests/*Test.cpp)

    add_executable(
      et-conpty-output-helper
      test/helpers/ConPtyOutputHelper.cpp)
    et_warnings_as_errors(et-conpty-output-helper)

    # Same test set as Unix (see the else(WIN32) branch below): every test is
    # expected to compile and pass on Windows. Platform-impossible cases
    # SKIP at runtime with a reason instead of being excluded here.
    add_executable(et-test ${WINDOWS_TEST_SRCS} test/Main.cpp)
    target_include_directories(
      et-test PRIVATE test test/integration_tests test/unit_tests)
    add_dependencies(
      et-test
      generated-code
      TerminalCommon
      et-lib
      HtmCommon
      et-conpty-output-helper)
    target_link_libraries(
      et-test
      PRIVATE
      TerminalCommon
      HtmCommon
      et-lib
      Catch2::Catch2WithMain
      ${CMAKE_THREAD_LIBS_INIT}
      ${PROTOBUF_LIBS}
      ${sodium_LIBRARY_RELEASE}
      ${Boost_LIBRARIES}
      ${CORE_LIBRARIES})
    catch_discover_tests(
      et-test
      TEST_SPEC "~[.ghostty]"
      TEST_PREFIX "et-test."
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ADD_TAGS_AS_LABELS
      PROPERTIES TIMEOUT 600)
    add_sanitizers(et-test)
    et_warnings_as_errors(et-test)
    find_program(POWERSHELL_EXECUTABLE NAMES pwsh powershell REQUIRED)
    add_custom_target(
      windows-coverage
      COMMAND
        ${POWERSHELL_EXECUTABLE} -NoProfile -ExecutionPolicy Bypass -File
        ${CMAKE_SOURCE_DIR}/coverage-windows.ps1
        -BuildDirectory ${CMAKE_BINARY_DIR}
      WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
      USES_TERMINAL
      COMMENT "Running Windows tests with native Visual Studio coverage")
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_test(
        NAME windows_terminal_htm_headless_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/windows_terminal_htm_headless_e2e.py
          --htm $<TARGET_FILE:htm>
          --htmd $<TARGET_FILE:htmd>
          --iterations 1
      )
      set_tests_properties(
        windows_terminal_htm_headless_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 120
          LABELS "e2e;htm;system;windows"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
    endif()
    if(TARGET test)
      add_dependencies(test et-test)
    endif()
  endif()

else(WIN32)
  add_executable(etserver src/terminal/TerminalServerMainEntry.cpp)
  target_link_libraries(
    etserver
    LINK_PUBLIC
    TerminalCommon
    et-lib
    ${CMAKE_THREAD_LIBS_INIT}
    ${PROTOBUF_LIBS}
    ${sodium_LIBRARY_RELEASE}
    ${SELINUX_LIBRARIES}
    ${UTEMPTER_LIBRARIES}
    ${Boost_LIBRARIES}
    ${CORE_LIBRARIES})
  add_dependencies(etserver generated-code et-lib)
  decorate_target(etserver)

  add_executable(etterminal src/terminal/TerminalMainEntry.cpp)
  target_link_libraries(
    etterminal
    LINK_PUBLIC
    TerminalCommon
    et-lib
    ${CMAKE_THREAD_LIBS_INIT}
    ${PROTOBUF_LIBS}
    ${sodium_LIBRARY_RELEASE}
    ${SELINUX_LIBRARIES}
    ${UTEMPTER_LIBRARIES}
    ${Boost_LIBRARIES}
    ${CORE_LIBRARIES})
  add_dependencies(etterminal generated-code et-lib)
  decorate_target(etterminal)

  add_executable(etctl src/terminal/EtctlMain.cpp)
  target_link_libraries(
    etctl
    LINK_PUBLIC
    TerminalCommon
    et-lib
    ${CMAKE_THREAD_LIBS_INIT}
    ${PROTOBUF_LIBS}
    ${sodium_LIBRARY_RELEASE}
    ${SELINUX_LIBRARIES}
    ${UTEMPTER_LIBRARIES}
    ${Boost_LIBRARIES}
    ${CORE_LIBRARIES})
  add_dependencies(etctl generated-code et-lib)
  decorate_target(etctl)

  include(CTest)

  if(BUILD_TESTING)
    enable_testing()
    include(Catch)

    file(GLOB TEST_SRCS test/**/*Test.cpp)
    add_executable(
      et-test
      ${TEST_SRCS}
      test/Main.cpp
    )
    include_directories(
      test
      test/integration_tests
      test/unit_tests
    )

    add_dependencies(et-test generated-code TerminalCommon et-lib HtmCommon)
    target_link_libraries(
      et-test
      LINK_PUBLIC
      TerminalCommon
      HtmCommon
      et-lib
      Catch2::Catch2WithMain
      ${CMAKE_THREAD_LIBS_INIT}
      ${PROTOBUF_LIBS}
      ${sodium_LIBRARY_RELEASE}
      ${SELINUX_LIBRARIES}
      ${UTEMPTER_LIBRARIES}
      ${Boost_LIBRARIES}
      ${CORE_LIBRARIES})
    # iTerm2 / Ghostty / Hyper / WezTerm / Windows Terminal e2e stay opt-in
    # until those terminals speak tmux -CC against htm. Default ctest and
    # `./et-test` skip them. Run with:
    # Shared suites: layout, stress, corners, affinities, control-plane
    # (`--suite all`). Defaults for each emulator driver are `--suite all`.
    #   python3 test/system_tests/htm_gui_e2e.py --emulator ghostty --suite all
    #   python3 test/system_tests/htm_gui_e2e.py --emulator wezterm --suite all
    #   python3 test/system_tests/iterm2_htm_e2e.py --htm ./htm --htmd ./htmd
    #   python3 test/system_tests/hyper_htm_e2e.py --htm ./htm --htmd ./htmd
    #   python3 test/system_tests/wezterm_htm_e2e.py --htm ./htm --htmd ./htmd
    #   python3 test/system_tests/ghostty_htm_e2e.py --htm ./htm --htmd ./htmd
    #   python3 test/system_tests/hyper_htm_affinities_e2e.py --htm ./htm --htmd ./htmd
    #   py test/system_tests/windows_terminal_htm_e2e.py --wt wtd.exe --htm build/Release/htm.exe --htmd build/Release/htmd.exe
    if(NOT CMAKE_CROSSCOMPILING)
      catch_discover_tests(
        et-test
        TEST_SPEC "~[.ghostty]"
        TEST_PREFIX "et-test."
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        ADD_TAGS_AS_LABELS
        # RouterRestartTest runs full client/server/terminal stacks.
        PROPERTIES TIMEOUT 900
      )
    else()
      add_test(NAME et-test COMMAND et-test "~[.ghostty]")
    endif()
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_test(NAME et_forward_socket_e2e
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/system_tests/et_forward_socket_e2e.py
                $<TARGET_FILE:et> $<TARGET_FILE:etserver> $<TARGET_FILE:etterminal>)
      set_tests_properties(et_forward_socket_e2e PROPERTIES TIMEOUT 45 LABELS "e2e;et;system")
      add_test(
        NAME rpm_elf_noexecstack
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/rpm_elf_noexecstack_check.py
          $<TARGET_FILE:et>
          $<TARGET_FILE:etserver>
          $<TARGET_FILE:etterminal>
          $<TARGET_FILE:htm>
          $<TARGET_FILE:htmd>
      )
      set_tests_properties(rpm_elf_noexecstack PROPERTIES LABELS "security;packaging")
    endif()
    if(Python3_Interpreter_FOUND AND NOT WIN32)
      add_test(
        NAME htm_pty_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/htm_pty_e2e.py
          --htm $<TARGET_FILE:htm>
          --htmd $<TARGET_FILE:htmd>
      )
      set_tests_properties(
        htm_pty_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 120
          LABELS "e2e;htm;system"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME et_wall_tmux_cc_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/et_wall_tmux_cc_e2e.py
          --et $<TARGET_FILE:et>
          --etserver $<TARGET_FILE:etserver>
          --etterminal $<TARGET_FILE:etterminal>
      )
      set_tests_properties(
        et_wall_tmux_cc_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 90
          LABELS "e2e;et;system"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME htm_features_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/htm_features_e2e.py
          --htm $<TARGET_FILE:htm>
          --htmd $<TARGET_FILE:htmd>
      )
      set_tests_properties(
        htm_features_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 90
          LABELS "e2e;htm;system;features"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME htm_stress_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/htm_stress_e2e.py
          --htm $<TARGET_FILE:htm>
          --htmd $<TARGET_FILE:htmd>
      )
      set_tests_properties(
        htm_stress_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 180
          LABELS "e2e;htm;system;stress"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME et_background_process_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/et_background_process_e2e.py
          --et $<TARGET_FILE:et>
          --etserver $<TARGET_FILE:etserver>
          --etterminal $<TARGET_FILE:etterminal>
      )
      set_tests_properties(
        et_background_process_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 60
          LABELS "e2e;et;system"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME etserver_immediate_disconnect_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/etserver_immediate_disconnect_e2e.py
          --etserver $<TARGET_FILE:etserver>
      )
      set_tests_properties(
        etserver_immediate_disconnect_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 30
          LABELS "e2e;et;system"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME et_idle_cpu_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/et_idle_cpu_e2e.py
          --et $<TARGET_FILE:et>
          --etserver $<TARGET_FILE:etserver>
          --etterminal $<TARGET_FILE:etterminal>
      )
      set_tests_properties(
        et_idle_cpu_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 60
          LABELS "e2e;et;system"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
      add_test(
        NAME x11_forwarding_e2e
        COMMAND
          ${Python3_EXECUTABLE}
          ${CMAKE_SOURCE_DIR}/test/system_tests/x11_forwarding_e2e.py
          --et $<TARGET_FILE:et>
          --etserver $<TARGET_FILE:etserver>
          --etterminal $<TARGET_FILE:etterminal>
      )
      set_tests_properties(
        x11_forwarding_e2e
        PROPERTIES
          SKIP_RETURN_CODE 77
          TIMEOUT 90
          LABELS "e2e;et;system;x11"
          WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
          RUN_SERIAL TRUE
      )
    endif()
    # GUI e2e is not registered with CTest. Suites (layout, stress) are shared;
    # each emulator is a driver. Run:
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/htm_gui_e2e.py --emulator wezterm --suite all
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/iterm2_htm_e2e.py
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/iterm2_htm_stress_e2e.py
    # Autonomous macOS iTerm2 visual tests for tmux / tmux -CC Ctrl+C:
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/iterm2_tmux_ctrlc_e2e.py
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/hyper_htm_e2e.py
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/hyper_htm_stress_e2e.py
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/wezterm_htm_e2e.py
    #   python3 ${CMAKE_SOURCE_DIR}/test/system_tests/wezterm_htm_stress_e2e.py
    # Windows Terminal interactive e2e (requires unlocked desktop):
    #   py ${CMAKE_SOURCE_DIR}/test/system_tests/windows_terminal_htm_e2e.py --wt wt.exe --htm build/Release/htm.exe --htmd build/Release/htmd.exe
    add_sanitizers(et-test)
    et_warnings_as_errors(et-test)
    if(TARGET test)
      add_dependencies(test et-test)
    endif()
  endif()

  if(BUILD_TESTING AND FUZZING)
    add_executable(
      TerminalServerFuzzer
      test/TerminalServerFuzzer.cpp
      test/FuzzableTerminalServer.hpp
    )
    add_dependencies(TerminalServerFuzzer TerminalCommon et-lib)
    target_link_libraries(
      TerminalServerFuzzer
      TerminalCommon
      et-lib
      ${CMAKE_THREAD_LIBS_INIT}
      ${PROTOBUF_LIBS}
      ${sodium_LIBRARY_RELEASE}
      ${SELINUX_LIBRARIES}
      ${UTEMPTER_LIBRARIES}
      ${Boost_LIBRARIES}
      ${CORE_LIBRARIES})
    decorate_fuzzer(TerminalServerFuzzer)

    add_executable(
      TerminalServerRouterFuzzer
      test/TerminalServerRouterFuzzer.cpp
      test/FuzzableTerminalServer.hpp
    )
    add_dependencies(TerminalServerRouterFuzzer TerminalCommon et-lib)
    target_link_libraries(
      TerminalServerRouterFuzzer
      TerminalCommon
      et-lib
      ${CMAKE_THREAD_LIBS_INIT}
      ${PROTOBUF_LIBS}
      ${sodium_LIBRARY_RELEASE}
      ${SELINUX_LIBRARIES}
      ${UTEMPTER_LIBRARIES}
      ${Boost_LIBRARIES}
      ${CORE_LIBRARIES})
    decorate_fuzzer(TerminalServerRouterFuzzer)
  endif(BUILD_TESTING AND FUZZING)

  install(
    TARGETS etserver etterminal et etctl htm htmd
    PERMISSIONS
    OWNER_EXECUTE
    OWNER_WRITE
    OWNER_READ
    GROUP_EXECUTE
    GROUP_READ
    WORLD_EXECUTE
    WORLD_READ
    DESTINATION "bin")
  install(
    PROGRAMS scripts/et1
    DESTINATION "bin"
    PERMISSIONS
    OWNER_EXECUTE
    OWNER_WRITE
    OWNER_READ
    GROUP_EXECUTE
    GROUP_READ
    WORLD_EXECUTE
    WORLD_READ)

  if(INSTALL_BASH_COMPLETION)
    find_package(BashCompletion QUIET)
    if(NOT BASH_COMPLETION_COMPLETIONSDIR)
      find_package(PkgConfig QUIET)
      if(PKG_CONFIG_FOUND)
        pkg_get_variable(BASH_COMPLETION_COMPLETIONSDIR bash-completion completionsdir)
      endif()
    endif()

    if(BASH_COMPLETION_COMPLETIONSDIR)
      install(FILES scripts/et-completion.bash RENAME et DESTINATION ${BASH_COMPLETION_COMPLETIONSDIR})
    else()
      message(WARNING "Could not find bash completion directory. Skipping installation of bash completion script.")
    endif()
  endif()

  if(INSTALL_ZSH_COMPLETION)
    if(NOT ZSH_COMPLETIONS_DIR)
        include(GNUInstallDirs)
        set(ZSH_COMPLETIONS_DIR "${CMAKE_INSTALL_DATAROOTDIR}/zsh/site-functions")
    endif()
    install(FILES scripts/et-completion.zsh RENAME _et DESTINATION ${ZSH_COMPLETIONS_DIR})
  endif()
endif()

set(CPACK_PACKAGE_NAME "EternalTerminal")
set(CPACK_PACKAGE_VENDOR "https://github.com/MisterTea/EternalTerminal")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
  "Remote terminal for the busy and impatient")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${PROJECT_VERSION_PATCH})
set(CPACK_PACKAGE_INSTALL_DIRECTORY "EternalTerminal")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")

if(NOT CPACK_GENERATOR)
  SET(CPACK_GENERATOR "STGZ;TGZ;TZ;DEB")
endif()

SET(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA "${CMAKE_SOURCE_DIR}/debian/postinst;${CMAKE_SOURCE_DIR}/debian/postrm;${CMAKE_SOURCE_DIR}/debian/prerm")
# /usr/lib/systemd/system is on systemd's unit search path on every distro.
# /lib is a symlink owned by the filesystem package on merged-/usr systems, so
# an RPM that ships files under it conflicts with that package on install.
SET(CPACK_INSTALLED_DIRECTORIES "${CMAKE_SOURCE_DIR}/systemctl;/usr/lib/systemd/system" "${CMAKE_SOURCE_DIR}/etc;/etc")
SET(CPACK_DEBIAN_PACKAGE_MAINTAINER "Unmaintained")
SET(CPACK_DEBIAN_PACKAGE_DEPENDS "libprotobuf-dev, libc6 (>= 2.34), libgcc-s1 (>= 3.3.1), libstdc++6 (>= 12), libutempter0 (>= 1.1.5)")
SET(CPACK_DEBIAN_PACKAGE_SUGGESTS "systemd")

# RPM: named "et" like the Fedora and EPEL package, so either one upgrades the
# other in place rather than conflicting over the same files.
set(CPACK_RPM_PACKAGE_NAME "et")
set(CPACK_RPM_FILE_NAME "RPM-DEFAULT")
set(CPACK_RPM_PACKAGE_LICENSE "Apache-2.0")
set(CPACK_RPM_PACKAGE_URL "https://github.com/MisterTea/EternalTerminal")
set(CPACK_RPM_PACKAGE_DESCRIPTION
  "Eternal Terminal (ET) is a remote shell that automatically reconnects without interrupting the session.")
# xz payloads read on any rpm still in support; zstd needs rpm 4.14.
set(CPACK_RPM_COMPRESSION_TYPE "xz")
if(UTEMPTER_DLOPEN AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  # Weak, so the package installs where no repository ships libutempter.
  set(CPACK_RPM_PACKAGE_RECOMMENDS "libutempter.so.0()(64bit)")
endif()
set(CPACK_RPM_USER_FILELIST "%config(noreplace) /etc/et.cfg")
# Directories other packages own; listing them makes this package claim them.
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
  /usr/lib/systemd
  /usr/lib/systemd/system
  /usr/share/bash-completion
  /usr/share/bash-completion/completions
  /usr/share/zsh
  /usr/share/zsh/site-functions)
set(CPACK_RPM_POST_INSTALL_SCRIPT_FILE "${CMAKE_SOURCE_DIR}/rpm/post")
set(CPACK_RPM_PRE_UNINSTALL_SCRIPT_FILE "${CMAKE_SOURCE_DIR}/rpm/preun")
set(CPACK_RPM_POST_UNINSTALL_SCRIPT_FILE "${CMAKE_SOURCE_DIR}/rpm/postun")

if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(
      NAME et1_script
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/test/et1_script_test.py)
  endif()
endif()

# This must always be last!
include(CPack)
