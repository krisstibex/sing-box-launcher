cmake_minimum_required(VERSION 3.25)

project(sing-box-launcher VERSION 1.1.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(sing-box-launcher WIN32
    src/main.cpp
    resources/app.rc
)

target_include_directories(sing-box-launcher PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_compile_definitions(sing-box-launcher PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
)

target_link_libraries(sing-box-launcher PRIVATE
    comctl32
    shell32
    user32
    gdi32
    kernel32
)

if(MINGW)
    target_compile_options(sing-box-launcher PRIVATE
        -O2
        -Wall
        -Wextra
        -Wpedantic
    )
    target_link_options(sing-box-launcher PRIVATE
		-municode
		-static
		-static-libgcc
		-static-libstdc++
	)
endif()

set_target_properties(sing-box-launcher PROPERTIES
    OUTPUT_NAME "sing-box-launcher"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
