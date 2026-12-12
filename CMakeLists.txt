cmake_minimum_required(VERSION 3.16)

project(SerialChat VERSION 1.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(serial_chat WIN32
        main.cpp
        serial.cpp
        serial.h
        frame.cpp
        frame.h
        channel.cpp
        channel.h
        resources.rc
)

if(MSVC)
    # Статический runtime: exe запускается двойным кликом без установленного
    # Visual C++ Redistributable и без DLL MinGW.
    set_property(TARGET serial_chat PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    target_compile_options(serial_chat PRIVATE /utf-8)
    # resources.rc уже содержит app.manifest; иначе линковщик
    # встраивает второй манифест с тем же идентификатором.
    target_link_options(serial_chat PRIVATE /MANIFEST:NO)
else()
    # Самодостаточный exe: libstdc++/libgcc вшиваются в бинарник,
    # чтобы он запускался без DLL MinGW (в том числе под Wine).
    target_compile_options(serial_chat PRIVATE -O2 -s)
    target_link_options(serial_chat PRIVATE -static -static-libgcc -static-libstdc++)
endif()

target_link_libraries(serial_chat PRIVATE user32 gdi32 advapi32)
