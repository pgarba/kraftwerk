add_mlir_dialect_library(KraftwerkDexDialect
  DexDialect.cpp

  ADDITIONAL_HEADER_DIRS
  ${KRAFTWERK_SOURCE_DIR}/include/kraftwerk/Dialect/Dex

  DEPENDS
  MLIRDexOpsIncGen

  LINK_LIBS PUBLIC
  MLIRIR
  )
