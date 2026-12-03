# OBS plugin load smoke test (isolated HOME, real OBS binary on lap).
# The script skips with 77 when ports 11000/20010 are busy or OBS is absent.
# Precondition: build the obs-lovense-endpoint target first; CTest does not
# build tests. Run: cmake --build build --target obs-lovense-endpoint
if(NOT TARGET obs-lovense-endpoint)
  return()
endif()

add_test(
  NAME obs_load_smoke
  COMMAND bash "${PROJECT_SOURCE_DIR}/tests/obs_load_smoke.sh"
          "$<TARGET_FILE:obs-lovense-endpoint>"
)
set_tests_properties(obs_load_smoke PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 90
  WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
)
