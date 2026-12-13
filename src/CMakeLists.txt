# One static library per layer. Each layer owns src/<layer>/CMakeLists.txt.
# The front end of the receiver (phy/fe) is the lowest: the DSP library
# and the PHY use its filters and stages.
foreach(layer common phy/fe dsp crypto phy radio mac net monitor daemon)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${layer}/CMakeLists.txt)
    add_subdirectory(${layer})
  endif()
endforeach()
