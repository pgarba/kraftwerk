add_mlir_library(KraftwerkMBA
  ProveCondition.cpp
  SimplifyMBA.cpp

  LINK_LIBS PUBLIC
  MLIRArithDialect
  MLIRFuncDialect
  MLIRPass
  SiMBA::Core
  )
