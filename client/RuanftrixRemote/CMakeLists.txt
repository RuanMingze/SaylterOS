# ============================================================
# Ruanftrix Remote - Windows 客户端
# ------------------------------------------------------------
# 依赖 MinGW-w64（x86_64）或 MSVC：
#   - Direct2D / DirectWrite（系统组件）
#   - Winsock2
#   - 内核 crypto.c（P-256 / AES-GCM / HKDF / SHA-256）
#
# 构建：
#   cmake -S . -B build -G "MinGW Makefiles"
#   cmake --build build --config Release
# ============================================================

cmake_minimum_required(VERSION 3.16)
project(RuanftrixRemote LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

set(REMOTE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

add_executable(RuanftrixRemote WIN32
    main.cpp
    remote_session.cpp
    tls13_client.cpp
    "${REMOTE_ROOT}/src/kernel/crypto.c"
)

target_include_directories(RuanftrixRemote PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${REMOTE_ROOT}/src/include"
    "${REMOTE_ROOT}/src/kernel"
)

target_compile_definitions(RuanftrixRemote PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(RuanftrixRemote PRIVATE
    d2d1
    dwrite
    ws2_32
    bcrypt
    user32
    gdi32
    ole32
    uuid
)

if (MSVC)
    target_compile_options(RuanftrixRemote PRIVATE /W4 /utf-8)
    set_property(TARGET RuanftrixRemote PROPERTY LINK_FLAGS "/ENTRY:WinMainCRTStartup")
else()
    target_compile_options(RuanftrixRemote PRIVATE -Wall -Wextra)
    target_link_options(RuanftrixRemote PRIVATE -mwindows -static-libgcc -static-libstdc++)
endif()
