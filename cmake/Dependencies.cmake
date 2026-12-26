# Third-party dependencies. System packages win; otherwise pinned sources are
# fetched at configure time.
include(FetchContent)

find_package(zydis 4.1 CONFIG QUIET)
if(NOT zydis_FOUND)
  message(STATUS "Zydis: fetching v4.1.1")
  set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
  set(ZYDIS_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
  set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(zydis
    GIT_REPOSITORY https://github.com/zyantific/zydis.git
    GIT_TAG a2278f1d254e492f6a6b39f6cb5d1f5d515659dc # v4.1.1
    GIT_SHALLOW FALSE
    EXCLUDE_FROM_ALL)
  FetchContent_MakeAvailable(zydis)
  set_target_properties(Zydis Zycore PROPERTIES POSITION_INDEPENDENT_CODE ON)
  add_library(Zydis::Zydis ALIAS Zydis)
  # add_mlir_library builds obj.* targets that do not inherit
  # INTERFACE_COMPILE_DEFINITIONS from LINK_LIBS; tell Windows headers Zydis
  # is linked statically so symbols are not marked dllimport.
  add_compile_definitions(ZYDIS_STATIC_BUILD ZYCORE_STATIC_BUILD)
endif()

# Unicorn and SQLite: pkg-config where there is one (Linux); otherwise
# (Windows with vcpkg) a plain header and library search. Either way the
# targets are PkgConfig::UNICORN and PkgConfig::SQLITE3.
# No IMPORTED_TARGET for Unicorn: whether PkgConfig::UNICORN carries the
# library (linked build) or only its headers (runtime-loaded build) is decided
# below. pkg_check_modules still sets UNICORN_INCLUDE_DIRS as a hint.
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
  pkg_check_modules(UNICORN QUIET unicorn)
  pkg_check_modules(SQLITE3 QUIET IMPORTED_TARGET sqlite3)
endif()
function(kraftwerk_find_lib target header)
  if(TARGET PkgConfig::${target})
    return()
  endif()
  find_path(${target}_INCLUDE ${header})
  find_library(${target}_LIBRARY NAMES ${ARGN})
  if(NOT ${target}_INCLUDE OR NOT ${target}_LIBRARY)
    message(FATAL_ERROR "${target}: ${header} / ${ARGN} not found (pkg-config or CMAKE_PREFIX_PATH)")
  endif()
  add_library(PkgConfig::${target} INTERFACE IMPORTED GLOBAL)
  set_target_properties(PkgConfig::${target} PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES ${${target}_INCLUDE}
    INTERFACE_LINK_LIBRARIES ${${target}_LIBRARY})
  message(STATUS "${target}: ${${target}_LIBRARY}")
endfunction()
# Unicorn runs the emulation features: Studio's and the agent's emulate tool,
# PE loader emulation, the difftest harnesses. Unicorn is GPL-2.0-only, so how
# it is used decides the licence of what Kraftwerk ships:
#
#   KRAFTWERK_WITH_UNICORN=OFF
#       No emulator at all (lib/Emu/NoUnicorn.cpp); the entry points report it.
#   KRAFTWERK_WITH_UNICORN=ON, KRAFTWERK_UNICORN_RUNTIME=OFF
#       Link libunicorn directly. The combined work is GPL-2.0; for development
#       only, not for redistribution.
#   KRAFTWERK_WITH_UNICORN=ON, KRAFTWERK_UNICORN_RUNTIME=ON  (release default)
#       Compile the emulation code against the Unicorn headers but do NOT link
#       libunicorn. lib/Emu/UnicornLoader.cpp loads a user-installed libunicorn
#       at runtime (dlopen / LoadLibrary). Kraftwerk ships no GPL code; the
#       features light up only on a machine that has libunicorn installed.
option(KRAFTWERK_WITH_UNICORN "Build the emulation features (needs the Unicorn API)" ON)
option(KRAFTWERK_UNICORN_RUNTIME "Load libunicorn at runtime (dlopen) instead of linking it; keeps the distribution free of GPL code" ON)
set(KRAFTWERK_HAVE_UNICORN OFF)
set(KRAFTWERK_UNICORN_LOADED OFF)
if(KRAFTWERK_WITH_UNICORN)
  if(KRAFTWERK_UNICORN_RUNTIME)
    # Headers only; the library is resolved at runtime, never linked or shipped.
    find_path(UNICORN_INCLUDE unicorn/unicorn.h HINTS ${UNICORN_INCLUDE_DIRS})
    if(NOT UNICORN_INCLUDE)
      message(FATAL_ERROR "Unicorn headers (unicorn/unicorn.h) not found; the "
        "runtime-loaded emulation build needs them at compile time "
        "(pkg-config, CMAKE_PREFIX_PATH, or -DUNICORN_INCLUDE=<dir>)")
    endif()
    # The dlopen shim: defines the uc_* entry points, loads a user-installed
    # libunicorn at runtime. Built as its own small static library and attached
    # to PkgConfig::UNICORN's interface, so every target that links Unicorn (the
    # emulator library and the difftest/flagcheck tools) picks it up unchanged.
    add_library(kraftwerk_unicorn_shim STATIC
      ${CMAKE_CURRENT_LIST_DIR}/../lib/Emu/UnicornLoader.cpp)
    target_include_directories(kraftwerk_unicorn_shim PRIVATE ${UNICORN_INCLUDE})
    target_compile_definitions(kraftwerk_unicorn_shim
      PRIVATE KRAFTWERK_HAVE_UNICORN KRAFTWERK_UNICORN_RUNTIME)
    set_target_properties(kraftwerk_unicorn_shim PROPERTIES
      POSITION_INDEPENDENT_CODE ON)
    if(CMAKE_DL_LIBS)
      target_link_libraries(kraftwerk_unicorn_shim PUBLIC ${CMAKE_DL_LIBS})
    endif()
    add_library(PkgConfig::UNICORN INTERFACE IMPORTED GLOBAL)
    set_target_properties(PkgConfig::UNICORN PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES ${UNICORN_INCLUDE}
      INTERFACE_LINK_LIBRARIES kraftwerk_unicorn_shim)
    set(KRAFTWERK_UNICORN_LOADED ON)
    add_compile_definitions(KRAFTWERK_HAVE_UNICORN KRAFTWERK_UNICORN_RUNTIME)
    message(STATUS "Unicorn: runtime-loaded via dlopen (headers: ${UNICORN_INCLUDE})")
  else()
    kraftwerk_find_lib(UNICORN unicorn/unicorn.h unicorn)
    add_compile_definitions(KRAFTWERK_HAVE_UNICORN)
    message(STATUS "Unicorn: linked (GPL-2.0; development build, not for redistribution)")
  endif()
  set(KRAFTWERK_HAVE_UNICORN ON)
endif()
kraftwerk_find_lib(SQLITE3 sqlite3.h sqlite3)

# SiMBA (MBA simplifier) as a library: the SiMBACore target of a SiMBA
# checkout with the core-library branch, built as its own CMake project
# against the same LLVM (its build flags differ from LLVM's: exceptions,
# Z3), then imported. Off unless -DKRAFTWERK_SIMBA_DIR=<checkout> is given.
set(KRAFTWERK_SIMBA_DIR "" CACHE PATH "SiMBA checkout providing SiMBACore")
set(KRAFTWERK_HAVE_SIMBA OFF)
if(KRAFTWERK_SIMBA_DIR)
  find_package(Z3 REQUIRED CONFIG)
  include(ExternalProject)
  set(SIMBA_BUILD ${CMAKE_BINARY_DIR}/simba)
  set(SIMBA_LIB
      ${SIMBA_BUILD}/${CMAKE_STATIC_LIBRARY_PREFIX}SiMBACore${CMAKE_STATIC_LIBRARY_SUFFIX})
  set(SIMBA_BUILD_ARGS -DCMAKE_BUILD_TYPE=Release)
  if(ANDROID)
    # The NDK's toolchain for the external build too. Not "Release": SiMBA
    # adds -march=native to that, which a cross-compiler has no meaning for.
    set(SIMBA_BUILD_ARGS -DCMAKE_BUILD_TYPE=RelWithDebInfo
        "-DCMAKE_CXX_FLAGS_RELWITHDEBINFO=-O3 -DNDEBUG"
        -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}
        -DANDROID_ABI=${ANDROID_ABI} -DANDROID_PLATFORM=${ANDROID_PLATFORM}
        -DANDROID_STL=${ANDROID_STL}
        -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH)
  endif()
  ExternalProject_Add(simba_core
    SOURCE_DIR ${KRAFTWERK_SIMBA_DIR}
    BINARY_DIR ${SIMBA_BUILD}
    CMAKE_ARGS -DSIMBA_CORE_ONLY=ON -DLLVM_DIR=${LLVM_DIR} -DZ3_DIR=${Z3_DIR}
               -DCMAKE_INSTALL_PREFIX=${SIMBA_BUILD}/install
               ${SIMBA_BUILD_ARGS}
               -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
               -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
    BUILD_COMMAND ${CMAKE_COMMAND} --build ${SIMBA_BUILD} --target SiMBACore
    BUILD_BYPRODUCTS ${SIMBA_LIB}
    BUILD_ALWAYS ON
    INSTALL_COMMAND "")
  add_library(SiMBA::Core STATIC IMPORTED GLOBAL)
  set_target_properties(SiMBA::Core PROPERTIES
    IMPORTED_LOCATION ${SIMBA_LIB}
    INTERFACE_INCLUDE_DIRECTORIES ${KRAFTWERK_SIMBA_DIR}/include)
  target_link_libraries(SiMBA::Core INTERFACE
    LLVMIRReader LLVMAsmParser LLVMBitReader LLVMCore LLVMSupport z3::libz3)
  add_dependencies(SiMBA::Core simba_core)
  if(ANDROID)
    # z3++.h (4.16) has plain `throw`s, which clang accepts without
    # exceptions in system headers only (elsewhere Z3 is in /usr/include).
    include_directories(SYSTEM ${Z3_CXX_INCLUDE_DIRS})
  endif()
  set(KRAFTWERK_HAVE_SIMBA ON)
  add_compile_definitions(KRAFTWERK_HAVE_SIMBA)
  message(STATUS "SiMBA: ${KRAFTWERK_SIMBA_DIR}")
endif()
