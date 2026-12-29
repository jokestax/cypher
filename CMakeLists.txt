cmake_minimum_required(VERSION 3.20)
project(kvmm LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(KVMM_SANITIZE "Build with ASan + UBSan" ON)

add_executable(kvmm src/main.cpp)
target_compile_options(kvmm PRIVATE -Wall -Wextra -Wpedantic -Wconversion -g)

if(KVMM_SANITIZE)
  target_compile_options(kvmm PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(kvmm PRIVATE -fsanitize=address,undefined)
endif()

# Guest images: flat binaries assembled with nasm.
find_program(NASM nasm REQUIRED)
set(GUESTS hello hello_rep)
set(GUEST_BINS)
foreach(g ${GUESTS})
  add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/${g}.bin
    COMMAND ${NASM} -f bin ${CMAKE_SOURCE_DIR}/guest/${g}.asm -o ${CMAKE_BINARY_DIR}/${g}.bin
    DEPENDS ${CMAKE_SOURCE_DIR}/guest/${g}.asm
    COMMENT "Assembling guest ${g}.bin")
  list(APPEND GUEST_BINS ${CMAKE_BINARY_DIR}/${g}.bin)
endforeach()
add_custom_target(guests ALL DEPENDS ${GUEST_BINS})
