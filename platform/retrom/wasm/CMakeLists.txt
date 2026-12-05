cmake_minimum_required(VERSION 3.20)
project(openshiina_retrom_wasm LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

get_filename_component(OPENSHIINA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

add_subdirectory("${OPENSHIINA_ROOT}/native" "${CMAKE_CURRENT_BINARY_DIR}/native" EXCLUDE_FROM_ALL)

# Deterministic build flags + native WASM exceptions + Wasm SIMD128 + Emscripten FreeType port
set(OPENSHIINA_WASM_FLAGS
    -fwasm-exceptions
    -sWASM_LEGACY_EXCEPTIONS=1
    -msimd128
    -sUSE_FREETYPE=1
    "-ffile-prefix-map=${OPENSHIINA_ROOT}=/src"
    "-fdebug-prefix-map=${OPENSHIINA_ROOT}=/src"
    "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=/build"
    "-fdebug-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=/build"
)

foreach(tgt IN ITEMS openshiina_core openshiina_audio openshiina_engine_static miniz audio_codecs zstd_dec)
    if(TARGET ${tgt})
        target_compile_options(${tgt} PRIVATE ${OPENSHIINA_WASM_FLAGS})
    endif()
endforeach()
if(TARGET miniz)
    target_compile_definitions(miniz PRIVATE
        MINIZ_USE_UNALIGNED_LOADS_AND_STORES=1
        MINIZ_LITTLE_ENDIAN=1
        MINIZ_HAS_64BIT_REGISTERS=1
    )
endif()

set(EMBEDDED_DATA_CPP "${CMAKE_CURRENT_BINARY_DIR}/embedded_data.cpp")
file(GLOB SCNOPS_FILES "${OPENSHIINA_ROOT}/src/OpenShiina.Core/Data/ScnOps/*.tsv")
add_custom_command(
    OUTPUT "${EMBEDDED_DATA_CPP}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/generate_embedded_data.py"
            "${OPENSHIINA_ROOT}/src/OpenShiina.Core/Data"
            "${EMBEDDED_DATA_CPP}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/generate_embedded_data.py"
            "${OPENSHIINA_ROOT}/src/OpenShiina.Core/Data/Formats.Json"
            ${SCNOPS_FILES}
    COMMENT "Generating deterministic embedded Formats.Json + ScnOps data"
)

add_executable(openshiina_wasm
    openshiina_wasm.cpp
    WebFonts.cpp
    "${EMBEDDED_DATA_CPP}"
)
target_include_directories(openshiina_wasm PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${OPENSHIINA_ROOT}/native/include"
    "${OPENSHIINA_ROOT}/native/src"
)
target_link_libraries(openshiina_wasm PRIVATE openshiina_engine_static)
target_compile_options(openshiina_wasm PRIVATE -Wall -Wextra -O3 ${OPENSHIINA_WASM_FLAGS})

set_target_properties(openshiina_wasm PROPERTIES
    SUFFIX ".mjs"
    OUTPUT_NAME "openshiina_wasm"
)

target_link_options(openshiina_wasm PRIVATE
    -fwasm-exceptions
    -sWASM_LEGACY_EXCEPTIONS=1
    -msimd128
    -sUSE_FREETYPE=1
    -sMODULARIZE=1
    -sEXPORT_ES6=1
    -sENVIRONMENT=web,worker,node
    -sALLOW_MEMORY_GROWTH=1
    -sINITIAL_MEMORY=67108864
    -sMAXIMUM_MEMORY=2147483648
    -sSTACK_SIZE=4194304
    -sEXIT_RUNTIME=0
    -sASSERTIONS=0
    -sFILESYSTEM=0
    -sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$stringToUTF8,$UTF8ToString,$lengthBytesUTF8
    -sEXPORTED_FUNCTIONS=_malloc,_free
    "-sEXPORTED_RUNTIME_METHODS=['HEAPU8','HEAPU32','HEAP32','HEAPF32','UTF8ToString','stringToUTF8','lengthBytesUTF8']"
)
