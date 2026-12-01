add_mlir_library(KraftwerkJIRToC
  JIRToLLVM.cpp
  JNIC.cpp
  PseudoJava.cpp

  LINK_LIBS PUBLIC
  KraftwerkJIR
  KraftwerkDex
  MLIRArithDialect
  MLIRControlFlowDialect
  MLIRFuncDialect
  MLIRIR
  MLIRArithToLLVM
  MLIRControlFlowToLLVM
  MLIRFuncToLLVM
  MLIRLLVMDialect
  MLIRBuiltinToLLVMIRTranslation
  MLIRLLVMToLLVMIRTranslation
  MLIRTargetLLVMIRExport
  MLIRTransforms
  )
