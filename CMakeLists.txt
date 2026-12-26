cmake_minimum_required(VERSION 3.16)
project(memory_allocators LANGUAGES CXX)

add_executable(memory_allocators main.cpp allocators.cpp)
set_target_properties(memory_allocators PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_compile_options(memory_allocators PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME allocators_check COMMAND memory_allocators --check)
