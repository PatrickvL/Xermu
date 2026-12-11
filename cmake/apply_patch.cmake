# Applies PATCH to the working directory (a FetchContent source tree) once:
# a patch already applied (a re-configure) is left as it is.
#   cmake -DPATCH=<file> -DGIT=<git> -P apply_patch.cmake
execute_process(COMMAND "${GIT}" apply --reverse --check "${PATCH}" RESULT_VARIABLE applied OUTPUT_QUIET ERROR_QUIET)
if(applied EQUAL 0)
    return()
endif()
execute_process(COMMAND "${GIT}" apply "${PATCH}" RESULT_VARIABLE failed)
if(NOT failed EQUAL 0)
    message(FATAL_ERROR "cannot apply ${PATCH}")
endif()
