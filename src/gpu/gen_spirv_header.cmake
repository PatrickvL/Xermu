# gen_spirv_header.cmake — Convert a SPIR-V binary to a C uint32_t array header.
# Usage: cmake -DSPV_FILE=path/to/shader.spv -DHEADER_FILE=path/to/output.h
#              -DARRAY_NAME=shader_name -P gen_spirv_header.cmake
# Two regex passes over the whole hex string (linear; a substring per word was
# quadratic: minutes for the large shaders).

file(READ "${SPV_FILE}" SPV_DATA HEX)
string(LENGTH "${SPV_DATA}" SPV_HEX_LEN)
math(EXPR SPV_WORD_COUNT "${SPV_HEX_LEN} / 8")

# SPIR-V is little-endian: each word's 4 hex byte pairs reversed.
string(REGEX REPLACE "(..)(..)(..)(..)" "0x\\4\\3\\2\\1u," ARRAY_BODY "${SPV_DATA}")
# 8 words per line.
string(REGEX REPLACE "((0x[0-9a-f]+u,)(0x[0-9a-f]+u,)(0x[0-9a-f]+u,)(0x[0-9a-f]+u,)(0x[0-9a-f]+u,)(0x[0-9a-f]+u,)(0x[0-9a-f]+u,)(0x[0-9a-f]+u,))"
       "\\1\n    " ARRAY_BODY "${ARRAY_BODY}")

file(WRITE "${HEADER_FILE}"
"// Auto-generated from ${SPV_FILE} — do not edit.\n"
"#pragma once\n"
"#include <cstdint>\n"
"static const uint32_t ${ARRAY_NAME}[] = {\n"
"    ${ARRAY_BODY}\n"
"};\n"
"static const uint32_t ${ARRAY_NAME}_size = ${SPV_WORD_COUNT};\n"
)
