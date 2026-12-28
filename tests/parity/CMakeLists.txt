cmake_minimum_required(VERSION 3.25)
project(PiratesParityPilot LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The parity pilot compares Windows x86 and x64 PE executables.")
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_executable(pilot-reference runner.cpp reference.c)
    target_compile_features(pilot-reference PRIVATE cxx_std_23)
else()
    add_executable(pilot-translated runner.cpp translated.cpp)
    target_compile_features(pilot-translated PRIVATE cxx_std_23)
endif()
