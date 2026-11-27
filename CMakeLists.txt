cmake_minimum_required(VERSION 3.20)
project(ScopedAssembly VERSION 0.12.2 LANGUAGES CXX)

add_executable(scoped-asm
    src/main.cpp
    src/source.cpp
    src/includes.cpp
    src/parser.cpp
    src/advanced.cpp
    src/aarch64.cpp
    src/compiletime.cpp
    src/registers.cpp
    src/controlflow.cpp
    src/tooling.cpp
    src/gas_macros.cpp)
target_compile_features(scoped-asm PRIVATE cxx_std_20)
target_include_directories(scoped-asm PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
install(TARGETS scoped-asm RUNTIME DESTINATION bin)

# From a parent project: sa_add_assembly(my_boot boot.sa [boot.s]).
# The generated target depends on the transpiler and its source file.
function(sa_add_assembly target input)
    if(ARGC LESS 2 OR ARGC GREATER 3)
        message(FATAL_ERROR "sa_add_assembly(target input [output])")
    endif()
    get_filename_component(source "${input}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    if(ARGC EQUAL 3)
        get_filename_component(output "${ARGV2}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    else()
        set(output "${CMAKE_CURRENT_BINARY_DIR}/${target}.s")
    endif()
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "$<TARGET_FILE:scoped-asm>" "${source}" -o "${output}" --depfile "${output}.d"
        DEPENDS scoped-asm "${source}"
        DEPFILE "${output}.d"
        VERBATIM)
    add_custom_target("${target}" DEPENDS "${output}")
endfunction()
