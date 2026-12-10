# Reject Win8+/Win10-only imports in a Windows 7 artifact.
#
# This is a build-time guard, not a substitute for loading the DLL on a real
# Windows 7 SP1 machine.  It catches the common regression where libuv 1.45+
# is linked into a Win7 build and the DLL cannot even start.
#
# Invoked by CMakeLists.txt after the shared target is linked:
#   cmake -DOBJDUMP=<tool> -DARTIFACT=<dll> -P check_win7_imports.cmake

if(NOT DEFINED OBJDUMP OR NOT DEFINED ARTIFACT)
  message(FATAL_ERROR "check_win7_imports.cmake requires -DOBJDUMP and -DARTIFACT")
endif()
if(NOT EXISTS "${ARTIFACT}")
  message(FATAL_ERROR "Win7 import check: artifact does not exist: ${ARTIFACT}")
endif()

execute_process(
  COMMAND "${OBJDUMP}" -p "${ARTIFACT}"
  RESULT_VARIABLE _uvcpp_import_rc
  OUTPUT_VARIABLE _uvcpp_import_out
  ERROR_VARIABLE _uvcpp_import_err)

if(NOT _uvcpp_import_rc EQUAL 0)
  message(FATAL_ERROR
    "Win7 import check: ${OBJDUMP} -p ${ARTIFACT} failed (${_uvcpp_import_rc}):\n${_uvcpp_import_err}")
endif()

set(_uvcpp_forbidden_imports
  GetSystemTimePreciseAsFileTime
  SetThreadDescription
  GetDpiForWindow
  CreateFile2)

set(_uvcpp_found_imports)
foreach(_uvcpp_symbol IN LISTS _uvcpp_forbidden_imports)
  string(FIND "${_uvcpp_import_out}" "${_uvcpp_symbol}" _uvcpp_symbol_pos)
  if(NOT _uvcpp_symbol_pos EQUAL -1)
    list(APPEND _uvcpp_found_imports "${_uvcpp_symbol}")
  endif()
endforeach()

if(_uvcpp_found_imports)
  string(REPLACE ";" ", " _uvcpp_found_text "${_uvcpp_found_imports}")
  message(FATAL_ERROR
    "Win7 import check failed for ${ARTIFACT}: Win8+/Win10-only imports found: "
    "${_uvcpp_found_text}. Rebuild with libuv 1.40.0 and _WIN32_WINNT=0x0601.")
endif()

message(STATUS "Win7 import check: no Win8+/Win10-only imports in ${ARTIFACT}")
