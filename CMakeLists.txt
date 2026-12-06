cmake_minimum_required(VERSION 3.24)
project(task_skip LANGUAGES C CXX)
include(${SHVI_SDK}/sdk/cmake/ShviMod.cmake)
set(MINHOOK_DIR ${SHVI_SDK}/build/_deps/minhook-src)
if(NOT EXISTS ${MINHOOK_DIR}/src/hook.c)
  include(FetchContent)
  FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        c3fcafdc10146beb5919319d0683e44e3c30d537  # v1.3.4
    SOURCE_SUBDIR  _no_cmake_)
  FetchContent_MakeAvailable(minhook)
  set(MINHOOK_DIR ${minhook_SOURCE_DIR})
endif()
add_library(minhook STATIC ${MINHOOK_DIR}/src/buffer.c ${MINHOOK_DIR}/src/hook.c ${MINHOOK_DIR}/src/trampoline.c ${MINHOOK_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${MINHOOK_DIR}/include)
shvi_add_mod(task_skip SOURCES src/main.cpp NO_INSTALL)
target_link_libraries(task_skip PRIVATE minhook)
target_compile_features(task_skip PRIVATE cxx_std_20)
