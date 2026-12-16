# Owner copy test (docs/FORK_DIVERGENCE.md#one-copy-per-process): many copies of SimpleKafka1C.dll in one
# process, as a non-isolated 1C connection loads them. No broker, e.g.:
#   cmake -S tests/owner-copy -B build/t/owner-copy -A x64
#   cmake --build build/t/owner-copy --config Release
#   build/t/owner-copy/Release/owner_copy build/Release/SimpleKafka1C.dll 300
cmake_minimum_required(VERSION 3.20)
project(owner_copy CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(HOST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../native-harness)
add_executable(owner_copy main.cpp ${HOST_DIR}/addin_host.cpp)
target_include_directories(owner_copy PRIVATE ${HOST_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
if(MSVC)
    target_compile_options(owner_copy PRIVATE /utf-8 /W4 /wd4201)
    target_compile_definitions(owner_copy PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_link_libraries(owner_copy PRIVATE ${CMAKE_DL_LIBS} pthread)
endif()
