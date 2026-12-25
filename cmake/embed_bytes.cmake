# embed_bytes.cmake — a file's bytes as a C array header.
# Usage: cmake -DIN_FILE=path -DHEADER_FILE=path/to/output.h -DARRAY_NAME=name -P embed_bytes.cmake
file(READ "${IN_FILE}" DATA HEX)
string(REGEX REPLACE "(..)" "0x\\1," BODY "${DATA}")
string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" BODY "${BODY}")
file(WRITE "${HEADER_FILE}"
"// Auto-generated from ${IN_FILE} — do not edit.\n"
"#pragma once\n"
"static const unsigned char ${ARRAY_NAME}[] = {\n${BODY}\n};\n")
