cmake_minimum_required(VERSION 3.24)
project(AndroidUsbCamera LANGUAGES CXX RC)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Use the x64 MSVC compiler with a Windows 11 SDK.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W4> $<$<COMPILE_LANGUAGE:CXX>:/EHsc> $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(UsbCameraSource SHARED camera.cpp camera.def version.rc)
target_compile_definitions(UsbCameraSource PRIVATE CAMERA_COMPONENT_DLL)
target_link_libraries(UsbCameraSource PRIVATE mfplat mfuuid mfsensorgroup ole32 advapi32 runtimeobject)

add_executable(AndroidUsbCamera WIN32 app.cpp receiver.cpp quality.cpp quality.rc version.rc)
target_link_libraries(AndroidUsbCamera PRIVATE mfplat mf mfuuid mfsensorgroup wmcodecdspuuid
    ole32 ws2_32 advapi32 avrt propsys shell32 bcrypt setupapi comctl32 dwmapi uxtheme secur32 crypt32 iphlpapi)
