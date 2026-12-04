cmake_minimum_required(VERSION 3.25)
project(ComLkaiiuPulseWslfs LANGUAGES CXX)

# Point this at <pulse-source>/sdk/native/include, either with
#   -DPULSE_SDK_INCLUDE=D:/path/to/pulse/sdk/native/include
# or by exporting the PULSE_SDK_INCLUDE environment variable.
if(NOT DEFINED PULSE_SDK_INCLUDE AND DEFINED ENV{PULSE_SDK_INCLUDE})
    set(PULSE_SDK_INCLUDE "$ENV{PULSE_SDK_INCLUDE}")
endif()
set(PULSE_SDK_INCLUDE "${PULSE_SDK_INCLUDE}" CACHE PATH "Public Pulse SDK include directory")
if(NOT PULSE_SDK_INCLUDE)
    message(FATAL_ERROR "PULSE_SDK_INCLUDE is not set; point it at <pulse-source>/sdk/native/include")
endif()
add_library(com_lkaiiu_pulse_wslfs SHARED plugin.cpp)
target_include_directories(com_lkaiiu_pulse_wslfs PRIVATE "${PULSE_SDK_INCLUDE}")
target_compile_features(com_lkaiiu_pulse_wslfs PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(com_lkaiiu_pulse_wslfs PRIVATE /W4 /permissive- /utf-8 /EHsc)
    set_target_properties(com_lkaiiu_pulse_wslfs PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
