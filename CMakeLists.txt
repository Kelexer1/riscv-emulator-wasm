cmake_minimum_required(VERSION 3.21)

if(NOT DEFINED CMAKE_C_COMPILER)
    set(CMAKE_C_COMPILER gcc)
endif()

project(RISCV-WASM LANGUAGES C)
set(CMAKE_C_STANDARD 23)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(RISCV_ASSEMBLER_DIR "${CMAKE_SOURCE_DIR}/riscv-assembler" CACHE PATH "assembler dir")
set(RISCV_EMULATOR_DIR "${CMAKE_SOURCE_DIR}/riscv-emulator" CACHE PATH "emulator dir")

if(NOT EXISTS "${RISCV_EMULATOR_DIR}/src")
    message(FATAL_ERROR "riscv-emulator sources not found at ${RISCV_EMULATOR_DIR}")
endif()

if(NOT EXISTS "${RISCV_ASSEMBLER_DIR}/src")
    message(FATAL_ERROR "riscv-assembler not found at ${RISCV_ASSEMBLER_DIR}")
endif()

add_compile_options(-Wall -Wextra -Werror -pedantic)

if(EMSCRIPTEN)
    set(WASM_API_SOURCE "${CMAKE_SOURCE_DIR}/wasm/wasm_api.c" CACHE FILEPATH "wasm binding dir")
    set(WASM_OUTPUT_DIR "${CMAKE_BINARY_DIR}" CACHE PATH "output dir")

    file(GLOB WASM_CORE_SOURCES CONFIGURE_DEPENDS "${RISCV_EMULATOR_DIR}/src/*.c")
    list(FILTER WASM_CORE_SOURCES EXCLUDE REGEX ".*/(main|debugger_cli)\\.c$")

    file(GLOB WASM_ASSEMBLER_SOURCES CONFIGURE_DEPENDS "${RISCV_ASSEMBLER_DIR}/src/*.c")
    list(FILTER WASM_ASSEMBLER_SOURCES EXCLUDE REGEX ".*/main\\.c$")

    # arena.c, helper.c, riscv.c, instruction_to_binary.c, and symbol_table.c exist in BOTH
    # repos (they predate the split) and define several of the same function names. Linking
    # both copies unmodified fails with "multiple definition" errors, and blindly allowing
    # duplicates is not safe here: the two copies of get_format() disagree on FENCE/FENCE_I
    # (the assembler never needed to support those), so whichever one happened to win the link
    # would silently mis-disassemble fence instructions. Instead, rename just the assembler's
    # copies of the colliding symbols at compile time, so both implementations coexist and the
    # emulator's copies -- the ones wasm_api.c's headers actually declare -- stay canonical.
    set(WASM_ASSEMBLER_SYMBOL_RENAMES
        arena_alloc=asmc_arena_alloc
        arena_free=asmc_arena_free
        arena_init=asmc_arena_init
        print_binary=asmc_print_binary
        strlenequal=asmc_strlenequal
        get_format=asmc_get_format
        mnemonic_to_str=asmc_mnemonic_to_str
        parse_directive=asmc_parse_directive
        parse_mnemonic=asmc_parse_mnemonic
        parse_pseudo=asmc_parse_pseudo
        parse_register=asmc_parse_register
        free_symbol_table=asmc_free_symbol_table
        resolve_symbol=asmc_resolve_symbol
        value_to_symbol=asmc_value_to_symbol
    )
    set_source_files_properties(${WASM_ASSEMBLER_SOURCES} PROPERTIES
        COMPILE_DEFINITIONS "${WASM_ASSEMBLER_SYMBOL_RENAMES}"
    )

    add_executable(riscv-wasm ${WASM_CORE_SOURCES} ${WASM_ASSEMBLER_SOURCES} ${WASM_API_SOURCE})
    target_include_directories(riscv-wasm PRIVATE "${RISCV_EMULATOR_DIR}/include" "${RISCV_ASSEMBLER_DIR}/include")

    set_target_properties(riscv-wasm PROPERTIES
        OUTPUT_NAME riscv
        RUNTIME_OUTPUT_DIRECTORY "${WASM_OUTPUT_DIR}"
    )

    target_link_options(riscv-wasm PRIVATE
        -sMODULARIZE=1
        -sEXPORT_ES6=1
        -sEXPORT_NAME=createRiscv
        -sENVIRONMENT=web,worker,node
        -sALLOW_MEMORY_GROWTH=1
        -sEXPORTED_FUNCTIONS=_malloc,_free
        -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,stringToUTF8,lengthBytesUTF8
    )
else()
    message(FATAL_ERROR "Emscripten not detected")
endif()