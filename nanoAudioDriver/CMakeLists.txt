cmake_minimum_required(VERSION 3.16)
project(nanoAudio LANGUAGES CXX)  # versão: nanoAudioVersion.h

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(nanoAudioDriver SHARED
    nanoAudioDriver.h
    nanoAudioDriver.cpp
    nanoAudioCaptureFifo.h
    nanoAudioVolume.h
    nanoAudioConfig.h
    nanoAudioConfig.cpp
    nanoAudioDriver.def
)

target_compile_definitions(nanoAudioDriver PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(nanoAudioDriver PRIVATE
    ole32
    uuid
    avrt
    winmm
    user32
    gdi32
    advapi32
    comctl32
    ksuser
)

if(MSVC)
    target_compile_options(nanoAudioDriver PRIVATE /W4 /O2 /EHsc /utf-8)
endif()

# Atualizador automático (executável separado)
add_executable(nanoAudioUpdater WIN32 nanoAudioUpdater.cpp nanoAudioVersion.h)
target_compile_definitions(nanoAudioUpdater PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_sources(nanoAudioUpdater PRIVATE nanoAudioUpdateState.h)
target_link_libraries(nanoAudioUpdater PRIVATE winhttp bcrypt rstrtmgr shell32 user32 advapi32)
if(MINGW)
    target_link_options(nanoAudioUpdater PRIVATE -municode)
endif()

# Teste do FIFO de captura, sem placa de som (rode com ctest)
enable_testing()
find_package(Threads REQUIRED)
add_executable(nanoAudioFifoTest tests/nanoAudioFifoTest.cpp nanoAudioCaptureFifo.h)
target_include_directories(nanoAudioFifoTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(nanoAudioFifoTest PRIVATE Threads::Threads)
if(MSVC)
    target_compile_options(nanoAudioFifoTest PRIVATE /W4 /utf-8)
else()
    target_compile_options(nanoAudioFifoTest PRIVATE -O2)
endif()
add_test(NAME nanoAudioFifoTest COMMAND nanoAudioFifoTest)
