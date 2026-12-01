add_mlir_library(KraftwerkJIRToC
  JNIC.cpp
  PseudoJava.cpp

  LINK_LIBS PUBLIC
  KraftwerkJIR
  KraftwerkDex
  MLIRArithDialect
  MLIRControlFlowDialect
  MLIRFuncDialect
  MLIRIR
  )
