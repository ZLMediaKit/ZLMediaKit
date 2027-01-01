set(ZLMRUST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/rust" CACHE PATH "ZLMRust Cargo workspace (override to use a separate checkout)")
if(NOT EXISTS "${ZLMRUST_DIR}/crates/zlm-ffi/Cargo.toml")
  message(FATAL_ERROR "Missing ZLMRust sources in ${ZLMRUST_DIR}; set -DZLMRUST_DIR=<ZLMRust workspace>")
endif()
find_program(ZLM_CARGO cargo)
find_program(ZLM_CBINDGEN cbindgen)
if(NOT ZLM_CARGO OR NOT ZLM_CBINDGEN)
  message(FATAL_ERROR "ENABLE_RUST_PARSER requires cargo and cbindgen")
endif()
if(CMAKE_CROSSCOMPILING)
  message(FATAL_ERROR "ENABLE_RUST_PARSER requires a native build; a host archive cannot be linked to a cross target")
endif()

set(ZLMRUST_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/zlmrust")
set(ZLMRUST_ARCHIVE "${ZLMRUST_BUILD_DIR}/release/${CMAKE_STATIC_LIBRARY_PREFIX}zlm_ffi${CMAKE_STATIC_LIBRARY_SUFFIX}")
set(ZLMRUST_HEADER "${ZLMRUST_BUILD_DIR}/include/zlm_ffi.h")
file(MAKE_DIRECTORY "${ZLMRUST_BUILD_DIR}/include")
# Cargo tracks file additions, removals and path dependencies itself.
add_custom_target(zlm_rust_build
  COMMAND "${ZLM_CARGO}" build --release --locked --offline -p zlm-ffi --target-dir "${ZLMRUST_BUILD_DIR}"
  COMMAND "${ZLM_CBINDGEN}" --config crates/zlm-ffi/cbindgen.toml --crate zlm-ffi --output "${ZLMRUST_HEADER}"
  BYPRODUCTS "${ZLMRUST_ARCHIVE}" "${ZLMRUST_HEADER}"
  WORKING_DIRECTORY "${ZLMRUST_DIR}"
  VERBATIM)
add_library(zlm_rust STATIC IMPORTED GLOBAL)
set_target_properties(zlm_rust PROPERTIES
  IMPORTED_LOCATION "${ZLMRUST_ARCHIVE}"
  INTERFACE_INCLUDE_DIRECTORIES "${ZLMRUST_BUILD_DIR}/include")
add_dependencies(zlm_rust zlm_rust_build)
if(WIN32)
  target_link_libraries(zlm_rust INTERFACE ws2_32 userenv bcrypt ntdll advapi32)
elseif(UNIX)
  target_link_libraries(zlm_rust INTERFACE ${CMAKE_DL_LIBS} pthread m)
endif()
