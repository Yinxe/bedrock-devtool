cmake_minimum_required(VERSION 3.22)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(bedrock_devtool LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# 全局隐藏符号可见性：第三方头文件（fmt / nlohmann）全部按隐藏可见性编译，
# 最终只导出注册入口。
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

# ---- mod 元信息 ----
# 名称 / 作者 / 支持的 Minecraft 版本写在 manifest.json，打包时由 cmake/pack.py 读取。
set(MOD_ID "bedrock_devtool" CACHE STRING "LeviLauncher mod 包目录名，也是运行时 mod 标识")
set(MOD_VERSION "0.1.0" CACHE STRING "mod 版本（manifest 与产物命名共用）")
set(MOD_LIBRARY_NAME "bedrock_devtool" CACHE STRING "原生库名，不含 lib 前缀与 .so 后缀")

# 构建标识：每次构建自动生成，同时写入二进制、manifest 版本与产物文件名。
# 格式：月日时分秒，如 1216183000。可用环境变量 MOD_BUILD_ID 覆盖。
if(DEFINED ENV{MOD_BUILD_ID} AND NOT "$ENV{MOD_BUILD_ID}" STREQUAL "")
    set(MOD_BUILD_ID "$ENV{MOD_BUILD_ID}")
else()
    string(TIMESTAMP MOD_BUILD_ID "%m%d%H%M%S")
endif()
set(MOD_FULL_VERSION "${MOD_VERSION}+${MOD_BUILD_ID}")
message(STATUS "构建标识: ${MOD_BUILD_ID}")

# ---- 本地依赖（third_party/，不联网、不依赖外部仓库）----
set(THIRD_PARTY_DIR "${CMAKE_CURRENT_LIST_DIR}/third_party")
set(PRELOADER_SDK_DIR "${THIRD_PARTY_DIR}/preloader-sdk")
set(FMT_DIR "${THIRD_PARTY_DIR}/fmt")
set(NLOHMANN_DIR "${THIRD_PARTY_DIR}/nlohmann")

foreach(_required
        "${PRELOADER_SDK_DIR}/pl/Mod.hpp"
        "${FMT_DIR}/include/fmt/format.h"
        "${NLOHMANN_DIR}/nlohmann/json.hpp")
    if(NOT EXISTS "${_required}")
        message(FATAL_ERROR "缺少本地依赖文件：${_required}")
    endif()
endforeach()

# ---- preloader 链接桩 ----
# 启动器用 System.loadLibrary 加载 preloader（RTLD_LOCAL），符号不全局可见。
# 编一个 soname 为 libpreloader.so 的桩库，让 mod 通过 DT_NEEDED 依赖它；
# 运行时链接器匹配已加载的真实 preloader 解析 pl::* 符号。
add_library(preloader_stub SHARED cmake/stub/preloader_stub.cpp)
set_target_properties(preloader_stub PROPERTIES
    OUTPUT_NAME preloader
    PREFIX lib
    SUFFIX .so
    CXX_VISIBILITY_PRESET default)
target_include_directories(preloader_stub PRIVATE
    "${PRELOADER_SDK_DIR}"
    "${FMT_DIR}/include")
target_compile_definitions(preloader_stub PRIVATE FMT_HEADER_ONLY=1)
target_link_options(preloader_stub PRIVATE -Wl,-soname,libpreloader.so -nostdlib)

# ---- 原生库 ----
add_library(${MOD_LIBRARY_NAME} SHARED
    src/main.cpp
    src/Mod.cpp
    src/GameAccess.cpp
    src/VersionAdapter.cpp
    src/GameLog.cpp
    src/ClientInstance.cpp
    src/CommandSender.cpp
    src/Log.cpp
    src/FileLog.cpp
    src/NativeModAccess.cpp
    src/BridgeServer.cpp
    src/Config.cpp
    src/MessageDedup.cpp
    src/FeedbackVerdict.cpp
    src/Utf8.cpp)

target_include_directories(${MOD_LIBRARY_NAME} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/include"
    "${PRELOADER_SDK_DIR}"
    "${FMT_DIR}/include"
    "${NLOHMANN_DIR}")

# 把构建标识编进二进制，运行时打印，用于确认导入的是哪一版。
target_compile_definitions(${MOD_LIBRARY_NAME} PRIVATE
    RCB_BUILD_ID="${MOD_BUILD_ID}"
    FMT_HEADER_ONLY=1)

# 只导出注册入口，其余符号全部隐藏。
target_link_options(${MOD_LIBRARY_NAME} PRIVATE
    -Wl,--version-script=${CMAKE_CURRENT_LIST_DIR}/cmake/export.map
    -Wl,--exclude-libs,ALL)

target_link_libraries(${MOD_LIBRARY_NAME} PRIVATE preloader_stub)

target_compile_options(${MOD_LIBRARY_NAME} PRIVATE
    $<$<COMPILE_LANG_AND_ID:CXX,Clang,GNU>:-Wall -Wextra -Wpedantic>
    $<$<COMPILE_LANG_AND_ID:CXX,Clang,GNU>:-fvisibility=hidden -fvisibility-inlines-hidden>)

target_link_options(${MOD_LIBRARY_NAME} PRIVATE
    -Wl,-z,max-page-size=16384
    -Wl,-soname,lib${MOD_LIBRARY_NAME}.so
    # 官方 Android toolchain 的 Release 默认带 -g，会把十几 MB 调试信息打进
    # .so；自定义 host toolchain 不会。Release 统一 strip，避免不同构建环境
    # 产物体积差异过大。动态符号（PLGetModRegistration）不受影响。
    $<$<CONFIG:Release>:-Wl,-s>)

if(ANDROID)
    find_library(LOG_LIB log REQUIRED)
    target_link_libraries(${MOD_LIBRARY_NAME} PRIVATE ${LOG_LIB})
endif()

# ---- 打包 .levipack ----
# 自定义 toolchain 走 Linux system name，CMAKE_ANDROID_ARCH_ABI 不会被设置，
# 因此这里给一个可覆盖的默认值。
set(MOD_ABI "${CMAKE_ANDROID_ARCH_ABI}")
if(NOT MOD_ABI)
    set(MOD_ABI "arm64-v8a")
endif()

set(LEVIPACK_FILE "${CMAKE_BINARY_DIR}/${MOD_ID}-${MOD_FULL_VERSION}-${MOD_ABI}.levipack")

# 打包用 Python zipfile 显式写条目：cmake -E tar 会写 data descriptor
# （通用标志位 bit3=1），Android 的 ZipInputStream 处理不了。
find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_custom_command(TARGET ${MOD_LIBRARY_NAME} POST_BUILD
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_LIST_DIR}/cmake/pack.py"
        --mod-id "${MOD_ID}"
        --manifest "${CMAKE_CURRENT_LIST_DIR}/manifest.json"
        --version "${MOD_FULL_VERSION}"
        --library "$<TARGET_FILE:${MOD_LIBRARY_NAME}>"
        --config-dir "${CMAKE_CURRENT_LIST_DIR}/config"
        --output "${LEVIPACK_FILE}"
    COMMENT "打包 ${MOD_ID}-${MOD_FULL_VERSION}-${MOD_ABI}.levipack")
