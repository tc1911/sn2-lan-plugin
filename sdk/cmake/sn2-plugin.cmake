get_filename_component(SN2_SDK_INCLUDE_DIR "${CMAKE_CURRENT_LIST_DIR}/../include" ABSOLUTE)

function(sn2_add_plugin target)
  target_include_directories(${target} PRIVATE "${SN2_SDK_INCLUDE_DIR}")
  set_target_properties(${target} PROPERTIES
    PREFIX ""
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
  )
  target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
  if(MINGW)
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic -Wno-unused-parameter
      -mcrtdll=ucrt
    )
    target_link_options(${target} PRIVATE
      -static -static-libgcc -static-libstdc++
      -mcrtdll=ucrt
    )
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
      target_compile_options(${target} PRIVATE -O2)
      target_link_options(${target} PRIVATE -s)
    endif()
  endif()
endfunction()
