find_package(ZLIB REQUIRED)
set(LLVM_LINK_COMPONENTS Support)
add_llvm_library(KraftwerkDex
  Apk.cpp
  ClassPath.cpp
  DexDump.cpp
  DexFile.cpp
  Instruction.cpp

  DEPENDS
  KraftwerkDexOpcodesIncGen

  LINK_LIBS
  ZLIB::ZLIB
  )
