cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(VitaBridge CXX C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Vita Bridge")
set(VITA_TITLEID  "VBRG00001")
set(VITA_VERSION  "01.00")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# -O2 + NEON; -fno-exceptions/-fno-rtti keep the binary and runtime memory small.
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS} -O2 -Wall -mfpu=neon -mfloat-abi=hard")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -Wall -mfpu=neon -mfloat-abi=hard -fno-exceptions -fno-rtti")

# stb_image.h comes from the nothings/stb repo; the GitHub workflow clones it and passes -DSTB_DIR=...
if(NOT DEFINED STB_DIR)
  message(FATAL_ERROR "Pass -DSTB_DIR=<folder containing stb_image.h>")
endif()
include_directories(${STB_DIR})

add_executable(${PROJECT_NAME}
  src/main_vita.cpp
  src/game.cpp
  src/world.cpp
  src/net_client.cpp
  src/platform.cpp
  src/map_view.cpp
  src/mesh.cpp
  src/mobmodel.cpp
  src/itemicon.cpp
  src/container_ui.cpp
  src/gl_view.cpp
  src/stb_impl.cpp
)

target_link_libraries(${PROJECT_NAME}
  vitaGL
  mathneon
  vitashark
  SceShaccCg_stub
  SceShaccCgExt
  taihen_stub
  SceGxm_stub
  SceCommonDialog_stub
  SceAppMgr_stub
  SceAppUtil_stub
  SceKernelDmacMgr_stub
  SceNet_stub
  SceNetCtl_stub
  SceSysmodule_stub
  SceCtrl_stub
  ScePower_stub
  SceLibKernel_stub
  SceKernelThreadMgr_stub
  SceProcessmgr_stub
  SceDisplay_stub
  SceSysmem_stub
  stdc++
  m
)

# ATTRIBUTE2=12 asks the system for the extended application memory budget.
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

vita_create_self(${PROJECT_NAME}.self ${PROJECT_NAME})
# Add `FILE sce_sys/icon0.png sce_sys/icon0.png` once you have a 128x128 8-bit (indexed) PNG icon.
vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} ${PROJECT_NAME}.self
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
)
