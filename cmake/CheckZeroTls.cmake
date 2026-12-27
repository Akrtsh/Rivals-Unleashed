# SPDX-License-Identifier: MIT
# Verifies a PE32+ x64 binary has an empty TLS directory (IMAGE_DIRECTORY_ENTRY_TLS).

if(NOT DEFINED PE_PATH)
    message(FATAL_ERROR "CheckZeroTls.cmake requires -DPE_PATH=<path>")
endif()

if(NOT EXISTS "${PE_PATH}")
    message(FATAL_ERROR "CheckZeroTls.cmake: file not found: ${PE_PATH}")
endif()

function(_read_le16 hex_str byte_off out_var)
    math(EXPR _p0 "${byte_off} * 2")
    math(EXPR _p1 "${_p0} + 2")
    string(SUBSTRING "${hex_str}" ${_p0} 2 _b0)
    string(SUBSTRING "${hex_str}" ${_p1} 2 _b1)
    math(EXPR _val "0x${_b1}${_b0}")
    set(${out_var} "${_val}" PARENT_SCOPE)
endfunction()

function(_read_le32 hex_str byte_off out_var)
    math(EXPR _p0 "${byte_off} * 2")
    math(EXPR _p1 "${_p0} + 2")
    math(EXPR _p2 "${_p0} + 4")
    math(EXPR _p3 "${_p0} + 6")
    string(SUBSTRING "${hex_str}" ${_p0} 2 _b0)
    string(SUBSTRING "${hex_str}" ${_p1} 2 _b1)
    string(SUBSTRING "${hex_str}" ${_p2} 2 _b2)
    string(SUBSTRING "${hex_str}" ${_p3} 2 _b3)
    math(EXPR _val "0x${_b3}${_b2}${_b1}${_b0}")
    set(${out_var} "${_val}" PARENT_SCOPE)
endfunction()

file(READ "${PE_PATH}" pe_hex LIMIT 4096 HEX)
string(LENGTH "${pe_hex}" hex_len)
if(hex_len LESS 256)
    message(FATAL_ERROR "CheckZeroTls.cmake: header too small in ${PE_PATH}")
endif()

string(SUBSTRING "${pe_hex}" 0 4 mz_magic)
if(NOT mz_magic STREQUAL "4d5a")
    message(FATAL_ERROR "CheckZeroTls.cmake: missing MZ signature in ${PE_PATH}")
endif()

_read_le32("${pe_hex}" 60 e_lfanew)
math(EXPR pe_end "(${e_lfanew} + 224) * 2")
if(pe_end GREATER hex_len)
    file(READ "${PE_PATH}" pe_hex OFFSET 0 LIMIT 65536 HEX)
    string(LENGTH "${pe_hex}" hex_len)
    if(pe_end GREATER hex_len)
        message(FATAL_ERROR "CheckZeroTls.cmake: PE header out of range in ${PE_PATH}")
    endif()
endif()

math(EXPR pe_sig_off "${e_lfanew} * 2")
string(SUBSTRING "${pe_hex}" ${pe_sig_off} 8 pe_sig)
if(NOT pe_sig STREQUAL "50450000")
    message(FATAL_ERROR "CheckZeroTls.cmake: missing PE signature in ${PE_PATH}")
endif()

math(EXPR opt_off "${e_lfanew} + 24")
_read_le16("${pe_hex}" ${opt_off} opt_magic)
if(NOT opt_magic EQUAL 523) # 0x020B PE32+
    message(FATAL_ERROR "CheckZeroTls.cmake: expected PE32+ (0x020B) in ${PE_PATH}, got ${opt_magic}")
endif()

# OptionalHeader64.DataDirectory[9] (TLS) is at opt_off + 112 + 9 * 8 = opt_off + 184.
math(EXPR tls_dir_off "${opt_off} + 184")
_read_le32("${pe_hex}" ${tls_dir_off} tls_rva)
math(EXPR tls_size_off "${tls_dir_off} + 4")
_read_le32("${pe_hex}" ${tls_size_off} tls_size)

if(NOT tls_rva EQUAL 0 OR NOT tls_size EQUAL 0)
    message(FATAL_ERROR "CheckZeroTls.cmake: ${PE_PATH} has non-empty TLS directory (rva=${tls_rva}, size=${tls_size}). Remove thread_local declarations.")
endif()

message(STATUS "Zero-TLS check passed: ${PE_PATH}")
