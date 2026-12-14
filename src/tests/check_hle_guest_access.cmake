# The HLE reaches guest memory only through gptr() / pptr() / GuestMem
# (src/systems/microsoft/xbox/hle/hle_kernel.hpp): exec.ram is the fastmem window in one
# memory mode and plain RAM in the other, and the XBE image is remapped, so
# indexing it with a guest address is wrong.  Fail on any raw use.
#   cmake -DHLE_DIR=<src/systems/microsoft/xbox/hle> -P check_hle_guest_access.cmake
file(GLOB sources "${HLE_DIR}/*.hpp" "${HLE_DIR}/*.cpp")
set(bad "")
foreach(f ${sources})
    file(STRINGS "${f}" lines)
    set(n 0)
    foreach(line IN LISTS lines)
        math(EXPR n "${n} + 1")
        if(line MATCHES "(exec(\\.|->)ram|sys\\.exec->ram) *(\\+|\\[)")
            list(APPEND bad "${f}:${n}: ${line}")
        endif()
    endforeach()
endforeach()
if(bad)
    list(JOIN bad "\n" msg)
    message(FATAL_ERROR "raw guest RAM access in the HLE (use gptr/pptr/GuestMem):\n${msg}")
endif()
