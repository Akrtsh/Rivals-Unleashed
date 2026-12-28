# SPDX-License-Identifier: MIT
# Stages the pinned signed AMD FidelityFX Upscaler DX12 DLL into build/<Config>/Scripts/.
# Uses a local file if LOCAL_PATH is provided, otherwise fetches once into CACHE_PATH
# from GPUOpen-LibrariesAndSDKs/FidelityFX-SDK and verifies its SHA-256 digest.

if(NOT DEFINED DST_PATH OR DST_PATH STREQUAL "")
    message(FATAL_ERROR "FetchFidelityFx.cmake requires -DDST_PATH=<path>")
endif()

if(NOT DEFINED CACHE_PATH OR CACHE_PATH STREQUAL "")
    message(FATAL_ERROR "FetchFidelityFx.cmake requires -DCACHE_PATH=<path>")
endif()

if(NOT DEFINED URL OR URL STREQUAL "")
    message(FATAL_ERROR "FetchFidelityFx.cmake requires -DURL=<url>")
endif()

if(NOT DEFINED EXPECTED_SHA256)
    set(EXPECTED_SHA256 "")
endif()
string(TOLOWER "${EXPECTED_SHA256}" expected_sha)

function(_file_matches_sha file_path req_sha out_var)
    if(NOT EXISTS "${file_path}")
        set(${out_var} FALSE PARENT_SCOPE)
        return()
    endif()
    if(req_sha STREQUAL "")
        set(${out_var} TRUE PARENT_SCOPE)
        return()
    endif()
    file(SHA256 "${file_path}" actual_sha)
    string(TOLOWER "${actual_sha}" actual_sha)
    if(actual_sha STREQUAL req_sha)
        set(${out_var} TRUE PARENT_SCOPE)
    else()
        set(${out_var} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(_copy_dll src_path dst_path)
    get_filename_component(dst_dir "${dst_path}" DIRECTORY)
    file(MAKE_DIRECTORY "${dst_dir}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${src_path}" "${dst_path}"
        RESULT_VARIABLE cp_res
    )
    if(NOT cp_res EQUAL 0)
        message(FATAL_ERROR "FetchFidelityFx.cmake: failed to copy '${src_path}' -> '${dst_path}' (exit ${cp_res})")
    endif()
endfunction()

if(DEFINED LOCAL_PATH AND NOT LOCAL_PATH STREQUAL "")
    if(NOT EXISTS "${LOCAL_PATH}")
        message(FATAL_ERROR "FetchFidelityFx.cmake: RU_FFX_UPSCALER_DLL not found: ${LOCAL_PATH}")
    endif()
    if(NOT expected_sha STREQUAL "")
        file(SHA256 "${LOCAL_PATH}" local_sha)
        string(TOLOWER "${local_sha}" local_sha)
        if(NOT local_sha STREQUAL expected_sha)
            message(FATAL_ERROR
                "FetchFidelityFx.cmake: SHA-256 mismatch for RU_FFX_UPSCALER_DLL (${LOCAL_PATH}).\n"
                "  expected: ${expected_sha}\n"
                "  actual:   ${local_sha}\n"
                "Pass -DRU_FFX_UPSCALER_SHA256=\"\" to bypass hash pinning for a custom DLL."
            )
        endif()
    endif()
    _copy_dll("${LOCAL_PATH}" "${DST_PATH}")
    message(STATUS "Staged FidelityFX Upscaler DLL from local path: ${DST_PATH}")
    return()
endif()

_file_matches_sha("${DST_PATH}" "${expected_sha}" dst_ok)
if(dst_ok)
    return()
endif()

_file_matches_sha("${CACHE_PATH}" "${expected_sha}" cache_ok)
if(NOT cache_ok)
    get_filename_component(cache_dir "${CACHE_PATH}" DIRECTORY)
    file(MAKE_DIRECTORY "${cache_dir}")
    set(tmp_path "${CACHE_PATH}.tmp")
    file(REMOVE "${tmp_path}")

    message(STATUS "Downloading amd_fidelityfx_upscaler_dx12.dll from AMD FidelityFX SDK...")
    set(dl_args TLS_VERIFY ON SHOW_PROGRESS STATUS dl_status)
    if(NOT expected_sha STREQUAL "")
        list(PREPEND dl_args EXPECTED_HASH "SHA256=${expected_sha}")
    endif()
    file(DOWNLOAD "${URL}" "${tmp_path}" ${dl_args})
    list(GET dl_status 0 dl_code)
    list(GET dl_status 1 dl_msg)
    if(NOT dl_code EQUAL 0)
        file(REMOVE "${tmp_path}")
        message(FATAL_ERROR
            "FetchFidelityFx.cmake: download failed (${dl_code}: ${dl_msg}).\n"
            "  URL: ${URL}\n"
            "For offline builds, pass -DRU_FFX_UPSCALER_DLL=<local_path> or -DRU_BUNDLE_FIDELITYFX=OFF."
        )
    endif()
    file(RENAME "${tmp_path}" "${CACHE_PATH}")
endif()

_copy_dll("${CACHE_PATH}" "${DST_PATH}")
message(STATUS "Staged FidelityFX Upscaler DLL: ${DST_PATH}")
