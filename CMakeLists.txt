cmake_minimum_required(VERSION 3.28)
project(FileStationDesktop VERSION 1.0.1 LANGUAGES C CXX RC)
if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Use the Visual Studio x64 toolchain for Windows.")
endif()

# Never fall back to a system-wide SDK. Use only the validated Public distribution.
set(public_sdk "${PROJECT_SOURCE_DIR}/third_party/jmn-sdk-0.6.3-public-windows-x86_64-release.tar.gz")
file(SHA256 "${public_sdk}" archive_hash)
if(NOT archive_hash STREQUAL "b2f6f4a396d5fb012f6b3d9fdcaec09612de580f77fab005c30509ea0f262eb2")
    message(FATAL_ERROR "Unexpected JMN Public SDK archive. Check your checkout.")
endif()
# The P2P header correction keeps the ABI and version of the original SDK.
string(SUBSTRING "${archive_hash}" 0 12 sdk_id)
set(JMN_SDK_ROOT "${PROJECT_BINARY_DIR}/jmn-public-${sdk_id}")
if(NOT EXISTS "${JMN_SDK_ROOT}/manifest.json")
    file(ARCHIVE_EXTRACT INPUT "${public_sdk}" DESTINATION "${JMN_SDK_ROOT}" TOUCH)
endif()
file(SHA256 "${JMN_SDK_ROOT}/manifest.json" manifest_hash)
if(NOT manifest_hash STREQUAL "afc8ec81143f42b13511c859d9d7a3792e2467432096faa68a477cb802694fff")
    message(FATAL_ERROR "Unexpected SDK manifest. Reconfigure in a fresh build directory.")
endif()
file(READ "${JMN_SDK_ROOT}/manifest.json" sdk_manifest)
string(JSON file_count LENGTH "${sdk_manifest}" files)
math(EXPR last_file "${file_count}-1")
foreach(i RANGE ${last_file})
    string(JSON name GET "${sdk_manifest}" files ${i} path)
    string(JSON expected GET "${sdk_manifest}" files ${i} sha256)
    file(SHA256 "${JMN_SDK_ROOT}/${name}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "JMN Public SDK verification failed for ${name}. Use a fresh build directory.")
    endif()
endforeach()
message(STATUS "JMN Public SDK 0.6.3 verified (${file_count} files)")

set(relay_program "${PROJECT_NAME}")
set(relay_description "什么寄吧 · 文件中转站")
set(SHIP_SERVER_URL "http://127.0.0.1:8080" CACHE STRING "Base URL for your file server")
if(NOT SHIP_SERVER_URL MATCHES "^https?://[a-zA-Z0-9._-]+(:[0-9]+)?(/[a-zA-Z0-9._/-]*)?$")
    message(FATAL_ERROR "Provide an HTTP(S) server URL without credentials or query parameters.")
endif()

option(RELAY_ENABLE_FFMPEG "Use bundled FFmpeg for universal video playback (HEVC, AV1, MKV, FLV, etc.)" OFF)

include("${JMN_SDK_ROOT}/cmake/JmnSDK.cmake")
include(third_party/RelayPDFium.cmake)
include(third_party/RelayFFmpeg.cmake)

# Compile with each consumer's CRT (the JMN SDK and console Debug settings differ).
add_library(relay_file_types INTERFACE)
target_sources(relay_file_types INTERFACE "${PROJECT_SOURCE_DIR}/src/file_type.cpp")
target_include_directories(relay_file_types INTERFACE "${PROJECT_SOURCE_DIR}/src")
target_compile_features(relay_file_types INTERFACE cxx_std_20)
target_compile_options(relay_file_types INTERFACE "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/utf-8>")

block()
    set(BUILD_SHARED_LIBS OFF)
    set(LUNASVG_BUILD_EXAMPLES OFF)
    # Path-only icons need no font scanning. MSVC 19.51 also hits C1001
    # optimizing PlutoVG's Windows font-file loader.
    set(LUNASVG_DISABLE_LOAD_SYSTEM_FONTS ON)
    set(PLUTOVG_DISABLE_FONT_FACE_CACHE_LOAD ON)
    if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
        get_target_property(CMAKE_MSVC_RUNTIME_LIBRARY cat_ui JMN_SDK_MSVC_RUNTIME)
    endif()
    add_subdirectory(third_party/lunasvg EXCLUDE_FROM_ALL)
endblock()

find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
file(GLOB icons CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/*.svg")
set(icon_header "${CMAKE_CURRENT_BINARY_DIR}/relay_icons.h")
set(icon_list "${CMAKE_CURRENT_BINARY_DIR}/relay_icons.txt")
file(GENERATE OUTPUT "${icon_list}" CONTENT "$<JOIN:${icons},\n>\n")
add_custom_command(OUTPUT "${icon_header}"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_icons.py" "${icon_header}" "${icon_list}"
    DEPENDS tools/embed_icons.py "${icon_list}" ${icons} VERBATIM)

add_custom_target(relay_action_icons DEPENDS "${icon_header}")

# One producer for the same file icon layers in the desktop app and Home Lab.
file(GLOB file_icons CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/resources/icons/files/*.svg")
set(file_icon_header "${PROJECT_BINARY_DIR}/relay_file_icons.h")
set(drag_icon_header "${PROJECT_BINARY_DIR}/relay_drag_icons.h")
add_custom_command(OUTPUT "${file_icon_header}" "${drag_icon_header}"
    COMMAND Python3::Interpreter -B "${PROJECT_SOURCE_DIR}/tools/embed_file_icons.py" "${file_icon_header}" "${drag_icon_header}" ${file_icons}
    DEPENDS tools/embed_file_icons.py tools/embed_icons.py tools/home_lab/folder_art.h resources/icons/drag/download.svg ${file_icons} VERBATIM)
add_custom_target(relay_file_icon_assets DEPENDS "${file_icon_header}" "${drag_icon_header}")

function(relay_enable_file_icons target)
    add_dependencies(${target} relay_file_icon_assets)
    target_sources(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src/svg_icon.cpp")
    target_include_directories(${target} BEFORE PRIVATE "${PROJECT_BINARY_DIR}")
    target_link_libraries(${target} PRIVATE lunasvg::lunasvg relay_file_types)
endfunction()

# Each application has its own generated header and directory-scoped source properties.
function(relay_add_desktop target entry)
    jmn_add_application(${target} "${entry}")
    set(chrome "${PROJECT_SOURCE_DIR}/src/window_chrome.cpp")
    set_source_files_properties("${JMN_SDK_ROOT}/share/jmn/ui_application_main.cpp" PROPERTIES HEADER_FILE_ONLY ON)
    set_property(SOURCE "${chrome}" APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_BINARY_DIR}/jmn-generated/${target}/jmn_application.jmn.h")
    target_sources(${target} PRIVATE "${chrome}" "${PROJECT_SOURCE_DIR}/src/window_drag.cpp"
        "${PROJECT_SOURCE_DIR}/src/window_pin.cpp")
    target_link_libraries(${target} PRIVATE comctl32)
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src")
    if(MSVC)
        # The UTF-8 generated view tree exceeds the COFF section limit in Debug.
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/bigobj>")
    endif()
endfunction()

# Native audio, video, drag and drop.
function(relay_enable_music target)
    set(music "${PROJECT_SOURCE_DIR}/ui/music")
    set(tools "${PROJECT_SOURCE_DIR}/tools")
    target_sources(${target} PRIVATE "${music}/playback_session.cpp" "${music}/tilt.cpp"
        "${tools}/cover_lab/catalog.cpp" "${tools}/video_lab/subtitle_input.cpp")
    target_include_directories(${target} PRIVATE "${music}" "${tools}/lyric_lab" "${tools}/video_lab")
    target_link_libraries(${target} PRIVATE shell32 ole32 uuid user32 comctl32 lunasvg::lunasvg plutovg::plutovg)
    set(assets "${PROJECT_SOURCE_DIR}/resources/video_lab/dusk-poster.png")
    foreach(asset IN LISTS assets)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${asset}" "$<TARGET_FILE_DIR:${target}>" VERBATIM)
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS "${asset}")
    endforeach()
endfunction()

function(relay_enable_pdf_reader target)
    add_dependencies(${target} relay_action_icons)
    target_include_directories(${target} PRIVATE "${PROJECT_BINARY_DIR}")
    target_sources(${target} PRIVATE
        "${PROJECT_SOURCE_DIR}/src/pdf_document.cpp" "${PROJECT_SOURCE_DIR}/src/pdf_dialogs.cpp"
        "${PROJECT_SOURCE_DIR}/ui/pdf/reader.cpp" "${PROJECT_SOURCE_DIR}/ui/pdf/ink.cpp"
        "${PROJECT_SOURCE_DIR}/ui/pdf/wheel.cpp")
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/ui/pdf")
    target_link_libraries(${target} PRIVATE shell32 ole32 uuid user32 gdi32 plutovg::plutovg)
    relay_enable_pdfium(${target})
endfunction()

add_subdirectory(tools/home_lab)

# Use the same adapted JMN editor menu as the offline browser.
foreach(view IN ITEMS main.jmn ui/workspace.jmn)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/${view}")
    file(READ "${PROJECT_SOURCE_DIR}/${view}" content)
    string(REPLACE "import \"ui/" "import \"${PROJECT_SOURCE_DIR}/ui/" content "${content}")
    string(REPLACE "import \"../tools/home_lab/" "import \"${RELAY_HOME_UI}/" content "${content}")
    string(REPLACE "import \"tools/home_lab/" "import \"${RELAY_HOME_UI}/" content "${content}")
    string(REPLACE "import \"${PROJECT_SOURCE_DIR}/ui/workspace.jmn\"" "import \"ui/workspace.jmn\"" content "${content}")
    string(REPLACE "import \"./" "import \"${PROJECT_SOURCE_DIR}/ui/" content "${content}")
    file(CONFIGURE OUTPUT "${PROJECT_BINARY_DIR}/desktop/${view}" CONTENT "${content}" @ONLY)
endforeach()
relay_add_desktop(FileStationDesktop "${PROJECT_BINARY_DIR}/desktop/main.jmn")
set_target_properties(FileStationDesktop PROPERTIES OUTPUT_NAME "${relay_program}")
if(WIN32)
    # The updater is a built-in resource. Rebuild it only if its local source
    # changes, and make the RC dependency explicit for Visual Studio.
    set(installer_source "${PROJECT_SOURCE_DIR}/tools/apply_update.cs")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${installer_source}")
    file(SHA256 "${installer_source}" installer_hash)
    set(installer_binary "${PROJECT_BINARY_DIR}/desktop/installer-${installer_hash}.exe")
    if(NOT EXISTS "${installer_binary}")
        file(TO_NATIVE_PATH "${installer_source}" native_source)
        file(TO_NATIVE_PATH "${installer_binary}" native_binary)
        execute_process(COMMAND "$ENV{SystemRoot}/Microsoft.NET/Framework64/v4.0.30319/csc.exe"
            /nologo /target:winexe /platform:x64 /optimize+ /r:System.IO.Compression.dll
            "/out:${native_binary}" "${native_source}" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    configure_file(src/relay_version.rc.in "${PROJECT_BINARY_DIR}/desktop/relay_version.rc" @ONLY)
    target_sources(FileStationDesktop PRIVATE "${PROJECT_BINARY_DIR}/desktop/relay_version.rc")
endif()
set(RELAY_GITHUB_REPOSITORY "" CACHE STRING "Public client Releases repository (owner/repository)")
if(RELAY_GITHUB_REPOSITORY AND
   (NOT RELAY_GITHUB_REPOSITORY MATCHES "^[a-zA-Z0-9][a-zA-Z0-9-]*/[a-zA-Z0-9_.-]+$" OR
    RELAY_GITHUB_REPOSITORY MATCHES "/[.][.]?$"))
    message(FATAL_ERROR "RELAY_GITHUB_REPOSITORY must be owner/repository")
endif()
target_compile_definitions(FileStationDesktop PRIVATE RELAY_GITHUB_REPOSITORY="${RELAY_GITHUB_REPOSITORY}")
target_compile_definitions(FileStationDesktop PRIVATE SHIP_SERVER_URL="${SHIP_SERVER_URL}")
target_compile_definitions(FileStationDesktop PRIVATE RELAY_DESKTOP_VERSION="${PROJECT_VERSION}")
target_sources(FileStationDesktop PRIVATE src/relay_update.cpp src/update_manifest.cpp
    src/update_signature.cpp src/update_install.cpp)
target_link_libraries(FileStationDesktop PRIVATE bcrypt crypt32 comdlg32)
target_compile_definitions(FileStationDesktop PRIVATE RELAY_PRODUCTION=1 RELAY_EMBEDDED_PLAYER=1)
target_include_directories(FileStationDesktop PRIVATE tools/home_lab)
target_sources(FileStationDesktop PRIVATE tools/home_lab/preferences.cpp tools/home_lab/feedback.cpp tools/home_lab/tag_store.cpp
    tools/home_lab/window_flight.cpp tools/home_lab/live_art.cpp tools/video_lab/transport.cpp)
target_link_libraries(FileStationDesktop PRIVATE winmm windowscodecs)
relay_enable_file_icons(FileStationDesktop)
relay_enable_music(FileStationDesktop)
relay_enable_ffmpeg(FileStationDesktop)

target_sources(FileStationDesktop PRIVATE
    src/fs_api.cpp
    src/http_client.cpp
    src/station_jobs.cpp
    src/transfer_store.cpp
    src/download_tree.cpp
    src/home_drop.cpp
    src/organizer_scan.cpp
    src/home_drag.cpp
    src/drag_cursor.cpp
    src/desktop_tray.cpp
)

target_include_directories(FileStationDesktop PRIVATE "${PROJECT_SOURCE_DIR}/third_party/nlohmann")

# WinHTTP 走系统库，不引入第三方 TLS 依赖。
target_link_libraries(FileStationDesktop PRIVATE winhttp crypt32 bcrypt winsqlite3 shell32 ole32 oleaut32 uuid user32 comctl32 gdi32 shcore)
relay_enable_pdf_reader(FileStationDesktop)
add_custom_command(TARGET FileStationDesktop POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SVG-NOTICES.txt"
        "$<TARGET_FILE_DIR:FileStationDesktop>/SVG-NOTICES.txt" VERBATIM)

# Publish just the desktop app, even when the build directory also holds labs.
block()
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
    include(InstallRequiredSystemLibraries)
    set(publish_relay "${CMAKE_COMMAND}"
        "-DCONFIG=$<CONFIG>" "-DAPP=$<TARGET_FILE:FileStationDesktop>"
        "-DCRT_DIR=${MSVC_CRT_DIR}"
        "-DENABLE_FFMPEG=$<BOOL:${RELAY_ENABLE_FFMPEG}>"
        "-DFFMPEG_DLL_CSV=${RELAY_FFMPEG_DLL_CSV}"
        -P "${PROJECT_SOURCE_DIR}/tools/publish_relay.cmake")
    add_custom_command(TARGET FileStationDesktop POST_BUILD COMMAND ${publish_relay} VERBATIM)
    # Also support restoring bin/ from an up-to-date build without relinking.
    add_custom_target(relay_bin ALL COMMAND ${publish_relay} DEPENDS FileStationDesktop VERBATIM)
endblock()
