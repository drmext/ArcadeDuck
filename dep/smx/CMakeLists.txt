# SPDX-FileCopyrightText: 2026 StillJC
# SPDX-License-Identifier: GPL-3.0-only

add_library(smx STATIC
  Windows/Helpers.cpp
  Windows/SMX.cpp
  Windows/SMXConfigPacket.cpp
  Windows/SMXDevice.cpp
  Windows/SMXDeviceConnection.cpp
  Windows/SMXDeviceSearch.cpp
  Windows/SMXDeviceSearchThreaded.cpp
  Windows/SMXGif.cpp
  Windows/SMXHelperThread.cpp
  Windows/SMXManager.cpp
  Windows/SMXPanelAnimation.cpp
  Windows/SMXPanelAnimationUpload.cpp
  Windows/SMXThread.cpp
)
target_include_directories(smx
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Windows
)
target_compile_definitions(smx PRIVATE UNICODE _UNICODE _HAS_STD_BYTE=0)
if(MSVC)
  target_compile_options(smx PRIVATE /EHsc /D_HAS_EXCEPTIONS=1)
else()
  target_compile_options(smx PRIVATE -fexceptions)
  target_compile_definitions(smx PRIVATE _HAS_EXCEPTIONS=1)
endif()
target_link_libraries(smx PUBLIC hid setupapi)
