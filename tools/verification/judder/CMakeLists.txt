# SPDX-License-Identifier: GPL-3.0-or-later
# The motion test application (README.md): runs in the session being tested;
# built where Vulkan and SDL3 are.
find_package(Vulkan QUIET)
find_package(SDL3 QUIET CONFIG)
if(Vulkan_FOUND AND SDL3_FOUND)
  add_executable(judder judder.cpp)
  target_link_libraries(judder PRIVATE SDL3::SDL3 Vulkan::Vulkan)
  target_compile_options(judder PRIVATE -Wno-missing-field-initializers)  # Vulkan's {sType} structs
  set_target_properties(judder PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
else()
  message(STATUS "judder not built: needs Vulkan and SDL3")
endif()
