add_mlir_library(KraftwerkTargetCommon
  ArchState.cpp
  Lifter.cpp
  Convention.cpp
  SemCore.cpp

  LINK_LIBS PUBLIC
  KraftwerkMach
  KraftwerkSupport
  MLIRControlFlowDialect
  MLIRArithDialect
  MLIRFuncDialect
  MLIRMathDialect
  )
