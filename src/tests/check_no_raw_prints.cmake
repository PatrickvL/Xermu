# Xermu's diagnostics go through xlog (src/cpu/log.hpp), which sends them to
# the selected sinks (none, a log file, the console) at a level threshold; a
# raw print to stdout/stderr bypasses that.  Fail on any in src/ outside
# src/tests and src/tools (the developer tools keep their console output).
#   cmake -DSRC_DIR=<src> -P check_no_raw_prints.cmake
file(GLOB_RECURSE sources "${SRC_DIR}/*.cpp" "${SRC_DIR}/*.hpp" "${SRC_DIR}/*.h" "${SRC_DIR}/*.c")
# printf / fprintf / vprintf / vfprintf / puts / fputs / putchar / perror,
# bare or std::-qualified (snprintf, vsnprintf and sprintf build strings and
# are fine), and std::cout / std::cerr / std::clog.
set(call_re "(^|[^A-Za-z0-9_])(v?f?printf|f?puts|putchar|perror) *\\(")
set(stream_re "std::(cout|cerr|clog)([^A-Za-z0-9_]|$)")
set(bad "")
foreach(f ${sources})
    file(RELATIVE_PATH rel "${SRC_DIR}" "${f}")
    if(rel MATCHES "^(tests|tools)/")
        continue()
    endif()
    # One list element per line: ';' and brackets would split or join
    # elements, so they are masked first.
    file(READ "${f}" text)
    string(REPLACE ";" "<sc>" text "${text}")
    string(REPLACE "[" "<lb>" text "${text}")
    string(REPLACE "]" "<rb>" text "${text}")
    string(REPLACE "\\" "<bs>" text "${text}")
    string(REPLACE "\n" ";" lines "${text}")
    set(n 0)
    foreach(line IN LISTS lines)
        math(EXPR n "${n} + 1")
        # Comments may name the functions.
        string(REGEX REPLACE "//.*$" "" code "${line}")
        if(code MATCHES "${call_re}" OR code MATCHES "${stream_re}")
            string(STRIP "${line}" shown)
            list(APPEND bad "src/${rel}:${n}: ${shown}")
        endif()
    endforeach()
endforeach()
if(bad)
    list(JOIN bad "\n" msg)
    string(REPLACE "<sc>" ";" msg "${msg}")
    string(REPLACE "<lb>" "[" msg "${msg}")
    string(REPLACE "<rb>" "]" msg "${msg}")
    string(REPLACE "<bs>" "\\" msg "${msg}")
    message(FATAL_ERROR
        "raw stdout/stderr output in src/ outside src/tests and src/tools:\n${msg}\n"
        "Fix: log through xlog instead (#include \"cpu/log.hpp\", "
        "xlog::print(xlog::Level::warning, \"[area] ...\\n\", ...)) at a fitting level "
        "(error, warning, info, debug; trace for output behind an environment switch).  "
        "Build multi-part lines first and log them once.  Output the user asked for on the "
        "command line (--version) goes through xlog::console().  fprintf into a file of "
        "your own is flagged too: format with snprintf and write it with fwrite, or use "
        "std::ofstream.")
endif()
