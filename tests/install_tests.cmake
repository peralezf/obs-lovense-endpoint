# install.sh smoke: fresh install, upgrade over a different .so, corrupt-so
# downgrade safety, then OBS loading the INSTALLED copy via obs_load_smoke.sh.
# Everything happens in a throwaway HOME under /tmp; the harness never frees
# ports and skips with 77 when 11000/20010 are held or OBS is unavailable.
#
# Heavy: install.sh always configures and builds in a fresh temp dir, so the
# three install phases cost ~3 full Release builds (SimpleBLE included).
# Off by default so `ctest` stays fast; enable with
#   cmake -DLOFL_ENABLE_INSTALL_TEST=ON ...
option(LOFL_ENABLE_INSTALL_TEST "Run the multi-build install.sh smoke" OFF)
if(NOT LOFL_ENABLE_INSTALL_TEST)
  return()
endif()
if(NOT TARGET obs-lovense-endpoint)
  return()
endif()

add_test(
  NAME install_upgrade
  COMMAND bash "${PROJECT_SOURCE_DIR}/tests/install_upgrade_smoke.sh"
          "$<TARGET_FILE:obs-lovense-endpoint>"
)
set_tests_properties(install_upgrade PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 5400
  LABELS long
  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
