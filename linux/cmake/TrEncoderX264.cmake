# Optional libx264 support for a CPU H.264 fallback. Hardware encoders remain preferred.
pkg_check_modules(X264 QUIET IMPORTED_TARGET x264)

function(tr_enable_x264_fallback target)
  if(X264_FOUND)
    target_sources(${target} PRIVATE src/encoder/tr_encoder_x264.c)
    target_compile_definitions(${target} PRIVATE TAILREMOTE_HAS_X264=1)
    target_link_libraries(${target} PRIVATE PkgConfig::X264)
    message(STATUS "libx264 found: CPU H.264 fallback enabled")
  else()
    message(STATUS "libx264 development files not found: CPU H.264 fallback disabled")
  endif()
endfunction()
