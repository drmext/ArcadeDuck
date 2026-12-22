# SPDX-FileCopyrightText: 2026 StillJC
# SPDX-License-Identifier: GPL-3.0-only

add_library(asio STATIC
  common/asio.cpp
  host/asiodrivers.cpp
  host/pc/asiolist.cpp
)
target_include_directories(asio
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/host ${CMAKE_CURRENT_SOURCE_DIR}/host/pc
)
target_compile_definitions(asio PRIVATE WINDOWS=1)
if(MSVC)
  target_compile_options(asio PRIVATE /UUNICODE /U_UNICODE)
endif()
target_link_libraries(asio PUBLIC ole32)
