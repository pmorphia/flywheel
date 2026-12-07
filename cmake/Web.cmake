# The web runtime: the same runtime archive built with Emscripten, which `flywheel --web` links
# programs against. Built only when Emscripten (emcmake and emcc) is found; set FLYWHEEL_WEB=OFF
# to skip it. Without it, `flywheel --web` reports that the web runtime is missing.
find_program(FW_EMCMAKE emcmake PATHS /usr/lib/emscripten $ENV{EMSDK}/upstream/emscripten)
find_program(FW_EMCC emcc PATHS /usr/lib/emscripten $ENV{EMSDK}/upstream/emscripten)
if(FW_EMCMAKE AND FW_EMCC)
  set(_fw_web_default ON)
else()
  set(_fw_web_default OFF)
endif()
option(FLYWHEEL_WEB "Build the web runtime for flywheel --web (needs Emscripten)" ${_fw_web_default})
if(NOT FLYWHEEL_WEB)
  message(STATUS "flywheel --web: Emscripten not found or FLYWHEEL_WEB=OFF; no web runtime")
  target_compile_definitions(flywheel PRIVATE FW_EMCC="" FW_WEB_RUNTIME="")
  return()
endif()
include(ExternalProject)
set(_fw_web_dir "${CMAKE_CURRENT_BINARY_DIR}/web-runtime")
set(_fw_web_archive "${_fw_web_dir}/libflywheel_runtime.a")
ExternalProject_Add(flywheel_runtime_web
  SOURCE_DIR "${PROJECT_SOURCE_DIR}"
  BINARY_DIR "${_fw_web_dir}"
  CONFIGURE_COMMAND ${FW_EMCMAKE} ${CMAKE_COMMAND} -S "${PROJECT_SOURCE_DIR}" -B "${_fw_web_dir}"
    -G "${CMAKE_GENERATOR}" -DCMAKE_BUILD_TYPE=Release -DFLYWHEEL_RUNTIME_ONLY=ON
    # The runtime catches C++ exceptions internally; Emscripten's are off unless asked for, and
    # its JS-based ones are the kind that work with Asyncify (flywheel --web links the same way).
    -DCMAKE_CXX_FLAGS=-fexceptions
    "-DFETCHCONTENT_SOURCE_DIR_SQLITE=${sqlite_SOURCE_DIR}"
    "-DFETCHCONTENT_SOURCE_DIR_MBEDTLS=${mbedtls_SOURCE_DIR}"
  BUILD_COMMAND ${CMAKE_COMMAND} --build "${_fw_web_dir}" --target flywheel_runtime
  INSTALL_COMMAND ""
  BUILD_ALWAYS ON
  BUILD_BYPRODUCTS "${_fw_web_archive}")
add_dependencies(flywheel flywheel_runtime_web)
message(STATUS "flywheel --web links with: ${FW_EMCC}")
target_compile_definitions(flywheel PRIVATE FW_EMCC="${FW_EMCC}" FW_WEB_RUNTIME="${_fw_web_archive}")
install(FILES "${_fw_web_archive}" DESTINATION lib/web)
