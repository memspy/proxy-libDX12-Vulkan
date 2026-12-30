cmake_minimum_required(VERSION 3.24)
project(fwproxy LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG v1.3.4)
FetchContent_MakeAvailable(minhook)

add_library(version SHARED src/proxy.cpp src/files.cpp src/pso.cpp src/version.def)
set_target_properties(version PROPERTIES PREFIX "")
target_compile_definitions(version PRIVATE UNICODE _UNICODE NOMINMAX _WIN32_WINNT=0x0A00)
target_link_libraries(version PRIVATE minhook dxguid)