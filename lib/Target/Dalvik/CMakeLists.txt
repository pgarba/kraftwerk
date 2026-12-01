add_mlir_library(KraftwerkDalvik
  AES.cpp
  Deobfuscate.cpp
  DexImport.cpp
  LiftJIR.cpp
  Program.cpp
  Smali.cpp

  LINK_LIBS PUBLIC
  KraftwerkDex
  KraftwerkDexDialect
  KraftwerkJIR
  MLIRArithDialect
  MLIRControlFlowDialect
  MLIRFuncDialect
  MLIRIR
  MLIRPass
  MLIRTransforms
  )
if(KRAFTWERK_HAVE_SIMBA)
  target_link_libraries(KraftwerkDalvik PUBLIC KraftwerkMBA)
endif()
