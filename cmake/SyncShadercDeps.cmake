# ==================================================================================================
# shaderc dependency bootstrap
# ==================================================================================================
# shaderc commits its own DEPS file but ignores the materialized third_party tree. A clean checkout
# therefore has the shaderc sources and DEPS, but no SPIRV-Tools/SPIRV-Headers/glslang. Run shaderc's
# own git-sync-deps when shaderc is requested and the nested tree is absent.
#
# Both the "is it there" test and the post-sync test look at every tree shaderc's build enters
# unconditionally, not just the first one. `utils/git-sync-deps` clones in parallel threads and a
# thread whose clone fails only prints a traceback - the script still exits 0 - so a sync can leave a
# tree missing. A probe that accepted such a partial result would skip syncing on every later
# configure, and the build would fail deep inside shaderc with "glslang was not found" and no way
# forward except deleting part of third_party by hand.
#
# Set CORAL_SHADERC_SYNC_DEPS=OFF to forbid network access during configure.

function(coral_sync_shaderc_deps shaderc_dir result_var)
  # Everything shaderc's third_party/CMakeLists.txt reads before it can produce a `shaderc` target:
  # SPIRV-Tools and glslang are fatal when absent, and glslang generates SPIR-V through SPIRV-Headers.
  set(_required
    "${shaderc_dir}/third_party/spirv-tools/CMakeLists.txt"
    "${shaderc_dir}/third_party/spirv-headers/CMakeLists.txt"
    "${shaderc_dir}/third_party/glslang/CMakeLists.txt")

  set(_missing "")
  foreach (_probe IN LISTS _required)
    if (NOT EXISTS "${_probe}")
      get_filename_component(_probe_dir "${_probe}" DIRECTORY)
      list(APPEND _missing "${_probe_dir}")
    endif ()
  endforeach ()

  if (NOT _missing)
    set(${result_var} TRUE PARENT_SCOPE)
    return()
  endif ()

  set(_missing_text "${_missing}")
  string(REPLACE ";" ", " _missing_text "${_missing_text}")

  if (NOT CORAL_SHADERC_SYNC_DEPS)
    message(STATUS "shaderc: ${_missing_text} is missing and CORAL_SHADERC_SYNC_DEPS=OFF")
    set(${result_var} FALSE PARENT_SCOPE)
    return()
  endif ()

  find_package(Python3 QUIET COMPONENTS Interpreter)
  if (NOT Python3_Interpreter_FOUND)
    message(WARNING "shaderc: ${_missing_text} is missing and Python3 was not found")
    set(${result_var} FALSE PARENT_SCOPE)
    return()
  endif ()

  # A checkout that exists but is not the top level of its own repository - an interrupted clone
  # leaves one behind - is reported by git-sync-deps and then skipped, so it would stay broken
  # across every run. Remove those directories before each attempt; they hold no usable sources.
  #
  # A failed clone is usually transient, and a retry is cheap for the trees that did arrive, so try
  # twice and verify the result rather than trusting git-sync-deps' exit status.
  set(_missing "")
  foreach (_attempt RANGE 1 2)
    set(_missing_text "${_missing}")
    string(REPLACE ";" ", " _missing_text "${_missing_text}")
    if (_attempt GREATER 1)
      message(STATUS "shaderc: retrying git-sync-deps; still missing: ${_missing_text}")
    else ()
      message(STATUS "shaderc: syncing DEPS into ${shaderc_dir}/third_party")
    endif ()

    set(_stale "")
    foreach (_probe IN LISTS _required)
      if (NOT EXISTS "${_probe}")
        get_filename_component(_probe_dir "${_probe}" DIRECTORY)
        if (IS_DIRECTORY "${_probe_dir}" AND NOT EXISTS "${_probe_dir}/.git")
          list(APPEND _stale "${_probe_dir}")
        endif ()
      endif ()
    endforeach ()
    if (_stale)
      message(STATUS "shaderc: removing incomplete checkout(s) before sync: ${_stale}")
      file(REMOVE_RECURSE ${_stale})
    endif ()

    execute_process(
      COMMAND "${Python3_EXECUTABLE}" "${shaderc_dir}/utils/git-sync-deps"
      WORKING_DIRECTORY "${shaderc_dir}"
      RESULT_VARIABLE _sync_result
      OUTPUT_VARIABLE _sync_stdout
      ERROR_VARIABLE _sync_stderr
      TIMEOUT 1800
    )
    if (NOT _sync_result EQUAL 0)
      message(WARNING "shaderc: git-sync-deps failed (${_sync_result})\n${_sync_stderr}")
    endif ()

    set(_missing "")
    foreach (_probe IN LISTS _required)
      if (NOT EXISTS "${_probe}")
        get_filename_component(_probe_dir "${_probe}" DIRECTORY)
        list(APPEND _missing "${_probe_dir}")
      endif ()
    endforeach ()
    if (NOT _missing)
      break()
    endif ()
  endforeach ()

  if (NOT _missing)
    set(${result_var} TRUE PARENT_SCOPE)
    return()
  endif ()

  message(WARNING
      "shaderc: git-sync-deps did not materialize ${_missing_text}. The shaderc build will be disabled "
      "for this configuration. Run the sync by hand and reconfigure:\n"
      "  ${Python3_EXECUTABLE} ${shaderc_dir}/utils/git-sync-deps (from ${shaderc_dir})")
  set(${result_var} FALSE PARENT_SCOPE)
endfunction()
