set(LLVM_OPTIONAL_SOURCES LoaderEmulator.cpp LoaderRun.cpp WideReturns.cpp WinEnvironment.cpp UnicornLoader.cpp NoUnicorn.cpp)
if(KRAFTWERK_HAVE_UNICORN)
  # The uc_* entry points come from libunicorn (linked build) or from the
  # dlopen shim attached to PkgConfig::UNICORN (runtime-loaded build); either
  # way, linking PkgConfig::UNICORN below is enough. UnicornLoader.cpp is built
  # by that shim (see cmake/Dependencies.cmake), not here.
  add_mlir_library(KraftwerkEmu
    LoaderEmulator.cpp
    LoaderRun.cpp
    WideReturns.cpp
    WinEnvironment.cpp

    LINK_LIBS PUBLIC
    KraftwerkSupport
    PkgConfig::UNICORN
    )
else()
  # The emulation API without an emulator (NoUnicorn.cpp also provides
  # service::emulateFunction, see lib/Service/CMakeLists.txt).
  add_mlir_library(KraftwerkEmu
    LoaderRun.cpp
    NoUnicorn.cpp

    LINK_LIBS PUBLIC
    KraftwerkSupport
    )
endif()
