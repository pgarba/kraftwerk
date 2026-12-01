add_llvm_executable(kraftwerk-dex kraftwerk-dex.cpp)
llvm_update_compile_flags(kraftwerk-dex)
target_link_libraries(kraftwerk-dex PRIVATE
  KraftwerkDalvik
  KraftwerkDex
  KraftwerkDexDialect
  KraftwerkJIRToC
  MLIRIR
  )
