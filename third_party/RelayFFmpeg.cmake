# Optional FFmpeg video decoding backend (LGPL shared SDK on Windows x64).
# When RELAY_ENABLE_FFMPEG is OFF (default), Relay builds with zero FFmpeg
# dependencies and uses only the JMN / Windows Media Foundation pipeline.

set(RELAY_FFMPEG_ROOT "${CMAKE_CURRENT_LIST_DIR}/ffmpeg" CACHE PATH
    "Path to Windows x64 FFmpeg shared SDK (used when RELAY_ENABLE_FFMPEG=ON)")
set(RELAY_FFMPEG_DLL_CSV "")

if(RELAY_ENABLE_FFMPEG)
    if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|aarch64)$" OR
       CMAKE_GENERATOR_PLATFORM MATCHES "ARM")
        message(FATAL_ERROR "RELAY_ENABLE_FFMPEG requires a Windows x64 target")
    endif()

    set(_ff_root "${RELAY_FFMPEG_ROOT}")
    if(NOT EXISTS "${_ff_root}/include/libavcodec/avcodec.h")
        message(FATAL_ERROR
            "RELAY_ENABLE_FFMPEG=ON, but FFmpeg headers were not found under '${_ff_root}/include'. "
            "Place a Windows x64 LGPL shared FFmpeg SDK in third_party/ffmpeg or set -DRELAY_FFMPEG_ROOT=<path>, "
            "or disable with -DRELAY_ENABLE_FFMPEG=OFF.")
    endif()

    set(_ff_components avformat avcodec avutil swscale swresample)
    set(_ff_libs "")
    set(_ff_dlls "")
    set(_ff_dll_names "")

    foreach(_comp IN LISTS _ff_components)
        set(_lib "${_ff_root}/lib/${_comp}.lib")
        if(NOT EXISTS "${_lib}")
            message(FATAL_ERROR "Missing FFmpeg import library: ${_lib}")
        endif()
        list(APPEND _ff_libs "${_lib}")

        file(GLOB _matches "${_ff_root}/bin/${_comp}-*.dll")
        list(LENGTH _matches _count)
        if(NOT _count EQUAL 1)
            message(FATAL_ERROR
                "Expected exactly one '${_comp}-*.dll' under '${_ff_root}/bin', found ${_count}")
        endif()
        list(GET _matches 0 _dll)
        list(APPEND _ff_dlls "${_dll}")
        get_filename_component(_dll_name "${_dll}" NAME)
        list(APPEND _ff_dll_names "${_dll_name}")
    endforeach()

    if(EXISTS "${_ff_root}/LICENSE.txt")
        set(_ff_license "${_ff_root}/LICENSE.txt")
    elseif(EXISTS "${_ff_root}/LICENSE")
        set(_ff_license "${_ff_root}/LICENSE")
    else()
        message(FATAL_ERROR "Missing FFmpeg LICENSE.txt under '${_ff_root}'")
    endif()

    add_library(relay_ffmpeg INTERFACE)
    target_include_directories(relay_ffmpeg SYSTEM INTERFACE "${_ff_root}/include")
    target_link_libraries(relay_ffmpeg INTERFACE ${_ff_libs} ole32 uuid)
    set_property(TARGET relay_ffmpeg PROPERTY RELAY_FFMPEG_DLLS "${_ff_dlls}")
    set_property(TARGET relay_ffmpeg PROPERTY RELAY_FFMPEG_LICENSE "${_ff_license}")

    string(JOIN "," RELAY_FFMPEG_DLL_CSV ${_ff_dll_names})
    message(STATUS "Relay FFmpeg backend enabled (${_ff_root}): ${RELAY_FFMPEG_DLL_CSV}")
endif()

function(relay_copy_ffmpeg_runtime target)
    if(RELAY_ENABLE_FFMPEG)
        get_target_property(_dlls relay_ffmpeg RELAY_FFMPEG_DLLS)
        get_target_property(_license relay_ffmpeg RELAY_FFMPEG_LICENSE)
        set(_out "$<TARGET_FILE_DIR:${target}>")

        foreach(_dll IN LISTS _dlls)
            get_filename_component(_name "${_dll}" NAME)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_dll}" "${_out}/${_name}"
                VERBATIM)
        endforeach()
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_out}/licenses/ffmpeg"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_license}" "${_out}/licenses/ffmpeg/LICENSE.txt"
            VERBATIM)
    endif()
endfunction()

function(relay_enable_ffmpeg target)
    if(RELAY_ENABLE_FFMPEG)
        target_compile_definitions(${target} PRIVATE RELAY_ENABLE_FFMPEG=1)
        target_sources(${target} PRIVATE "${PROJECT_SOURCE_DIR}/tools/video_lab/ffmpeg_transport.cpp")
        target_link_libraries(${target} PRIVATE relay_ffmpeg)
        relay_copy_ffmpeg_runtime(${target})
    else()
        target_compile_definitions(${target} PRIVATE RELAY_ENABLE_FFMPEG=0)
    endif()
endfunction()
