# 使用系统 clang + NDK sysroot 交叉编译到 Android arm64-v8a。
#
# 为什么需要这个文件：
#   1. NDK 官方只提供 x86_64 预编译工具链（toolchains/llvm/prebuilt/linux-x86_64），
#      在 aarch64 主机上无法执行（Exec format error）。
#   2. CMake 3.28 的 Android 平台模块（Platform/Android-*.cmake）会强制推导
#      老式 NDK 布局 <NDK>/platforms/android-<api>/arch-arm64（r28 已移除），
#      并把编译器改写为 <NDK>/toolchains/llvm/prebuilt/linux-x86/bin/clang++（目录名已变）。
#
# 因此这里不使用 CMAKE_SYSTEM_NAME=Android，而是设为 Linux 并手动指定
# --target=aarch64-linux-android28，让 clang 按 Android 目标生成代码。
# NDK 的 sysroot（头文件、库、compiler-rt）架构无关，可直接复用。
#
# 用法：cmake -DCMAKE_TOOLCHAIN_FILE=cmake/android-aarch64-host.cmake ...

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# NDK 路径：优先用 -DANDROID_NDK_HOME 传入的值，否则读环境变量。
# 注意 CMake 变量与环境变量是两个命名空间，环境变量必须用 $ENV{} 取。
if(NOT ANDROID_NDK_HOME)
    if(DEFINED ENV{ANDROID_NDK_HOME})
        set(ANDROID_NDK_HOME "$ENV{ANDROID_NDK_HOME}")
    endif()
endif()
if(NOT ANDROID_NDK_HOME)
    message(FATAL_ERROR "需要设置 ANDROID_NDK_HOME（-D 传入或环境变量）指向 NDK 根目录")
endif()

set(_ndk_prebuilt "${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64")
set(_ndk_sysroot "${_ndk_prebuilt}/sysroot")
set(_ndk_api "28")
set(_ndk_libdir "${_ndk_sysroot}/usr/lib/aarch64-linux-android/${_ndk_api}")
set(_ndk_builtins "${_ndk_prebuilt}/lib/clang/19/lib/linux/libclang_rt.builtins-aarch64-android.a")

if(NOT EXISTS "${_ndk_sysroot}/usr/include")
    message(FATAL_ERROR "NDK sysroot 不完整：${_ndk_sysroot}/usr/include 不存在")
endif()
if(NOT EXISTS "${_ndk_builtins}")
    message(FATAL_ERROR "找不到 compiler-rt 内建库：${_ndk_builtins}")
endif()

find_program(HOST_CLANG NAMES clang REQUIRED)
find_program(HOST_CLANGXX NAMES clang++ REQUIRED)
set(CMAKE_C_COMPILER "${HOST_CLANG}")
set(CMAKE_CXX_COMPILER "${HOST_CLANGXX}")

set(_target_triple "aarch64-linux-android${_ndk_api}")
set(_common_flags "--target=${_target_triple} --sysroot=${_ndk_sysroot} -D__ANDROID_API__=${_ndk_api}")

set(CMAKE_C_FLAGS_INIT "${_common_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_common_flags}")

# 链接：-nostdlib 阻止 clang 自动加 -lgcc（NDK 用 compiler-rt），
# 手动列出所有需要的库。c++_shared 与游戏共用同一份 libc++_shared.so。
set(_link_flags "-nostdlib ${_ndk_builtins} -L${_ndk_libdir} -lc++_shared -lc -ldl -lm")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_link_flags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_link_flags}")
set(CMAKE_CXX_STANDARD_LIBRARIES_INIT "")

set(CMAKE_SYSROOT "${_ndk_sysroot}")
set(CMAKE_FIND_ROOT_PATH "${_ndk_sysroot}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
