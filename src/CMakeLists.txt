# The `_quasar` extension module.
Python_add_library(_quasar MODULE WITH_SOABI module.cc deopt.cc hot_detection.cc
  feedback.cc hardware.cc code_cache.cc ir_builder.cc ir_verifier.cc codegen.cc
  record.cc runtime.cc compiler.cc jit.cc test_hooks.cc)
target_link_libraries(_quasar PRIVATE quasar_options asmjit::asmjit)
# AsmJit and the C++ library's templates would otherwise export their symbols,
# for any other copy of them in the process to bind to.
set(_exports "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
target_link_options(_quasar PRIVATE "LINKER:--version-script=${_exports}")
set_property(TARGET _quasar PROPERTY LINK_DEPENDS "${_exports}")
# Py_BUILD_CORE_MODULE opens CPython's internal headers: reading and writing
# interpreter frames has no public API.
target_compile_definitions(_quasar PRIVATE
  QUASAR_VERSION="${QUASAR_VERSION}" Py_BUILD_CORE_MODULE)

# Build the package in the build tree, not in the source tree: the extension is
# written next to a copy of the Python files, so tests can import it with
# PYTHONPATH=<build>/stage and nothing generated lands in the repository.
set(QUASAR_STAGE_DIR "${PROJECT_BINARY_DIR}/stage" CACHE INTERNAL "")
set_target_properties(_quasar PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${QUASAR_STAGE_DIR}/quasar")

# A separate always-run target rather than a POST_BUILD step: editing only the
# Python files must refresh the staged copy even though _quasar is up to date.
add_custom_target(quasar_python_stage ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
          "${PROJECT_SOURCE_DIR}/python/quasar" "${QUASAR_STAGE_DIR}/quasar"
  COMMENT "Staging the quasar Python package")
add_dependencies(quasar_python_stage _quasar)

# Wheels: scikit-build-core packages python/quasar (pyproject.toml) and picks
# the extension up from this install rule.
install(TARGETS _quasar LIBRARY DESTINATION quasar)
