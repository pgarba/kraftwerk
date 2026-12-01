add_mlir_dialect_library(KraftwerkJIR
  JIRDialect.cpp

  ADDITIONAL_HEADER_DIRS
  ${KRAFTWERK_SOURCE_DIR}/include/kraftwerk/Dialect/JIR

  DEPENDS
  MLIRJIROpsIncGen

  LINK_LIBS PUBLIC
  MLIRIR
  MLIRArithDialect
  MLIRControlFlowDialect
  MLIRFuncDialect
  MLIRSideEffectInterfaces
  MLIRControlFlowInterfaces
  )
