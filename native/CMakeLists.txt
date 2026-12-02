cmake_minimum_required(VERSION 3.21)
project(alpha_tether_host LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Use a Windows x64 MSVC toolchain.")
endif()

set(CRSDK_ROOT "" CACHE PATH "SimpleCli directory of the locally downloaded Sony SDK")
set(sdk_headers "${CRSDK_ROOT}/app/CRSDK")
set(sdk_runtime "${CRSDK_ROOT}/external/crsdk")
foreach(required
    "${sdk_headers}/CameraRemote_SDK.h"
    "${sdk_runtime}/Cr_Core.lib"
    "${sdk_runtime}/Cr_Core.dll"
    "${sdk_runtime}/CrAdapter/Cr_PTP_USB.dll"
)
    if(NOT EXISTS "${required}")
        message(FATAL_ERROR "Missing ${required}. Set CRSDK_ROOT to the SDK's SimpleCli directory.")
    endif()
endforeach()

add_executable(alpha_tether_host sony_host.cpp)
target_compile_features(alpha_tether_host PRIVATE cxx_std_17)
target_compile_definitions(alpha_tether_host PRIVATE UNICODE _UNICODE)
target_include_directories(alpha_tether_host PRIVATE "${sdk_headers}")
target_link_libraries(alpha_tether_host PRIVATE "${sdk_runtime}/Cr_Core.lib")
set_target_properties(alpha_tether_host PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreadedDLL)

foreach(dll Cr_Core.dll monitor_protocol.dll monitor_protocol_pf.dll)
    if(EXISTS "${sdk_runtime}/${dll}")
        add_custom_command(TARGET alpha_tether_host POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${sdk_runtime}/${dll}" "$<TARGET_FILE_DIR:alpha_tether_host>"
            VERBATIM)
    endif()
endforeach()
add_custom_command(TARGET alpha_tether_host POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
        "${sdk_runtime}/CrAdapter" "$<TARGET_FILE_DIR:alpha_tether_host>/CrAdapter"
    VERBATIM)
