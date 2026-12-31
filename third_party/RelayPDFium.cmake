# Use the checked-in Windows x64 build, independent of PATH and adjacent projects.
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|aarch64)$" OR CMAKE_GENERATOR_PLATFORM MATCHES "ARM")
    message(FATAL_ERROR "The bundled PDFium SDK requires a Windows x64 target")
endif()
set(pdfium_root "${CMAKE_CURRENT_LIST_DIR}/pdfium")
add_library(relay_pdfium SHARED IMPORTED)
set_target_properties(relay_pdfium PROPERTIES
    IMPORTED_LOCATION "${pdfium_root}/bin/pdfium.dll"
    IMPORTED_IMPLIB "${pdfium_root}/lib/pdfium.dll.lib"
    INTERFACE_INCLUDE_DIRECTORIES "${pdfium_root}/include")

function(relay_enable_pdfium target)
    target_link_libraries(${target} PRIVATE relay_pdfium)
    set(out "$<TARGET_FILE_DIR:${target}>")
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:relay_pdfium>" "${out}/pdfium.dll"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${pdfium_root}/licenses" "${out}/licenses/pdfium"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${pdfium_root}/LICENSE" "${out}/licenses/pdfium/LICENSE"
        VERBATIM)
endfunction()
