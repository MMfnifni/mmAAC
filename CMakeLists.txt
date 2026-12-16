cmake_minimum_required(VERSION 3.21)
project(mmAAC VERSION 1.6.0 LANGUAGES CXX RC)
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "ARM")
    message(FATAL_ERROR "mmAAC requires Windows x64.")
endif()
add_library(mmAAC_stream STATIC
    src/aac_bits.cpp src/aac_tables.cpp src/analysis.cpp src/audio_config.cpp
    src/band_extension.cpp src/encoding_plan.cpp src/fourier.cpp
    src/frame_analysis.cpp src/stream_encoder.cpp)
set_target_properties(mmAAC_stream PROPERTIES OUTPUT_NAME mmAAC.Stream)
target_include_directories(mmAAC_stream PUBLIC src)
target_compile_features(mmAAC_stream PUBLIC cxx_std_20)

add_executable(mmAAC src/main.cpp src/command_line.cpp src/encoder.cpp
    src/wave_reader.cpp src/adts.cpp src/mp4.cpp src/version.rc)
target_link_libraries(mmAAC PRIVATE mmAAC_stream)

function(mmaac_compile_options target)
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS NO)
    target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    if(MSVC)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W4;/permissive->")
        if(CMAKE_GENERATOR MATCHES "Visual Studio")
            target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/MP>)
        endif()
    elseif(MINGW)
        # OBS のプロセスにも，開発環境のランタイム DLL を要求しない。
        target_link_options(${target} PRIVATE -static)
    endif()
endfunction()
mmaac_compile_options(mmAAC)
mmaac_compile_options(mmAAC_stream)
if(MINGW)
    target_link_options(mmAAC PRIVATE -municode)
endif()

option(MMAAC_BUILD_OBS "Build the Windows x64 OBS Studio 33 plugin" OFF)
if(MMAAC_BUILD_OBS)
    add_subdirectory(obs)
endif()

option(MMAAC_BUILD_TESTS "Build AAC tests" OFF)
if(MMAAC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
