set(LLVM_LINK_COMPONENTS Core Support Passes AsmParser TransformUtils Target Object
  native nativecodegen)

set(KRAFTWERK_SERVICE_MBA)
if(KRAFTWERK_HAVE_SIMBA)
  set(KRAFTWERK_SERVICE_MBA KraftwerkMBA SiMBA::Core)
endif()

add_mlir_library(KraftwerkService
  Analysis.cpp
  Disassembler.cpp
  FunctionEmulator.cpp
  LiftPipeline.cpp
  LLVMMBA.cpp
  Patcher.cpp
  Session.cpp
  Tools.cpp

  LINK_LIBS PUBLIC
  KraftwerkX86
  KraftwerkEmu
  KraftwerkMachToLLVM
  KraftwerkSupport
  MLIRBuiltinToLLVMIRTranslation
  MLIRLLVMToLLVMIRTranslation
  MLIRLLVMIRTransforms
  MLIRTargetLLVMIRExport
  MLIRTransforms
  ${KRAFTWERK_SERVICE_MBA}
  PkgConfig::SQLITE3
  )
# Tool handlers report argument errors with exceptions.
target_compile_options(obj.KraftwerkService PRIVATE -fexceptions)
