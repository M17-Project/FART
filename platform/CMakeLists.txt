# Board support: one directory per board (see README.md). Each platform
# has an option FART_PLATFORM_<BOARD>, ON by default: every part of it
# that can be built on this host is built, as the core is. A part that
# needs a library of the board (for example liblinht-ctrl) is skipped
# when the library is missing.
foreach(board linht rpi-sx1255 generic)
  string(MAKE_C_IDENTIFIER ${board} _board)
  string(TOUPPER ${_board} _board)
  option(FART_PLATFORM_${_board} "Build platform/${board}" ON)
  if(FART_PLATFORM_${_board})
    add_subdirectory(${board})
  endif()
endforeach()
