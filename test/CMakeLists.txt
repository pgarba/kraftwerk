configure_lit_site_cfg(
  ${CMAKE_CURRENT_SOURCE_DIR}/lit.site.cfg.py.in
  ${CMAKE_CURRENT_BINARY_DIR}/lit.site.cfg.py
  MAIN_CONFIG
  ${CMAKE_CURRENT_SOURCE_DIR}/lit.cfg.py
)

set(KRAFTWERK_TEST_DEPENDS kraftwerk-opt kraftwerk-flagcheck kraftwerk-lift kraftwerk-difftest kraftwerk-server kraftwerk-dex)

add_lit_testsuite(check-kraftwerk "Running the Kraftwerk regression tests"
  ${CMAKE_CURRENT_BINARY_DIR}
  DEPENDS ${KRAFTWERK_TEST_DEPENDS}
)
