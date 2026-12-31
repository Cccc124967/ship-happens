if(NOT CONFIG STREQUAL "Release")
    return()
endif()

get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
get_filename_component(out "${APP}" DIRECTORY)
get_filename_component(program "${APP}" NAME)
if(NOT program STREQUAL "FileStationDesktop.exe")
    message(FATAL_ERROR "Unexpected executable")
endif()
set(bin "${root}/bin")
file(MAKE_DIRECTORY "${bin}")

function(copy_runtime source)
    get_filename_component(name "${source}" NAME)
    file(COPY_FILE "${source}" "${bin}/${name}" ONLY_IF_DIFFERENT INPUT_MAY_BE_RECENT)
endfunction()

# Both the desktop and the labs write to the same output directory. Keep this
# list explicit and copy the executable last, after its dependencies are ready.
foreach(name IN ITEMS msvcp140.dll msvcp140_atomic_wait.dll vcruntime140.dll vcruntime140_1.dll)
    copy_runtime("${CRT_DIR}/${name}")
endforeach()
copy_runtime("${root}/dist/Relay/vulkan-1.dll")
foreach(name IN ITEMS pdfium.dll dusk-poster.png SVG-NOTICES.txt)
    copy_runtime("${out}/${name}")
endforeach()
file(COPY "${out}/licenses/pdfium" DESTINATION "${bin}/licenses")
if(ENABLE_FFMPEG)
    string(REPLACE "," ";" _ff_dlls "${FFMPEG_DLL_CSV}")
    foreach(name IN LISTS _ff_dlls)
        if(name)
            copy_runtime("${out}/${name}")
        endif()
    endforeach()
    if(EXISTS "${out}/licenses/ffmpeg")
        file(COPY "${out}/licenses/ffmpeg" DESTINATION "${bin}/licenses")
    endif()
else()
    file(GLOB _stale_ff
        "${bin}/avcodec-*.dll"
        "${bin}/avformat-*.dll"
        "${bin}/avutil-*.dll"
        "${bin}/swscale-*.dll"
        "${bin}/swresample-*.dll")
    if(_stale_ff)
        file(REMOVE ${_stale_ff})
    endif()
    if(EXISTS "${bin}/licenses/ffmpeg")
        file(REMOVE_RECURSE "${bin}/licenses/ffmpeg")
    endif()
endif()
copy_runtime("${APP}")
message(STATUS "ship-happens Release -> ${bin}/${program} (FFmpeg=${ENABLE_FFMPEG})")
