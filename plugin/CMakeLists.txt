cmake_minimum_required(VERSION 3.10)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(ytrevive C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

# gnu11: GCC 15 defaults to C23, where taiHEN's TAI_CONTINUE (a call through "int (*)()")
# no longer accepts arguments
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -Wl,-q -Wall -O2 -nostdlib -fno-builtin")

add_executable(ytrevive
  src/main.c src/vita_platform.c src/minilibc.c
  ../core/auth.c ../core/buf.c ../core/yt.c ../core/gdata.c ../core/api.c ../core/media.c ../core/cJSON.c
)
target_link_libraries(ytrevive
  taihen_stub
  SceLibKernel_stub
  SceIofilemgr_stub
  SceKernelThreadMgr_stub
  SceSysmem_stub
  SceProcessmgr_stub
  SceKernelModulemgr_stub
  gcc
)
set_target_properties(ytrevive PROPERTIES LINK_FLAGS "-nostdlib")

# version shown in the log (CalVer, YY-MM-DD); main.c has a default
if(DEFINED YTR_VERSION)
  target_compile_definitions(ytrevive PRIVATE YTR_VERSION="${YTR_VERSION}")
endif()

vita_create_self(ytrevive.suprx ytrevive CONFIG exports.yml UNSAFE)
