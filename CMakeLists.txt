cmake_minimum_required(VERSION 3.21)

# ---------------------------------------------------------------------------
# 固定 vcpkg applocal 用的 PowerShell 路径
#
# vcpkg 会在 add_executable 时把 find_program(pwsh) 的结果缓存下来，并把这个
# 绝对路径写进工程文件的后构建步骤（跑 applocal.ps1 把 libcurl 等 DLL 拷到
# 输出目录）。若命中的 pwsh 来自临时/沙箱环境，路径一失效，构建就会以
# "系统找不到指定的路径" + MSB3073 失败，且错误信息完全看不出是 vcpkg 引起的。
#
# 这里在 project()（即加载 vcpkg 工具链）之前把变量钉到系统自带的
# Windows PowerShell：路径恒定存在，也不会随环境变化而失效。
# ---------------------------------------------------------------------------
if(WIN32)
    set(_slapi_system_powershell "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe")
    if(EXISTS "${_slapi_system_powershell}")
        set(Z_VCPKG_PWSH_PATH "${_slapi_system_powershell}" CACHE FILEPATH "PowerShell for vcpkg applocal" FORCE)
        set(Z_VCPKG_POWERSHELL_PATH "${_slapi_system_powershell}" CACHE INTERNAL "PowerShell for vcpkg applocal" FORCE)
    endif()
endif()

project(SimpleLLMAPI VERSION 0.4.7 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# 全局设定
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 当前阶段只编译 Release。多配置生成器（VS）下也收敛成单一 Release 配置。
if(MSVC AND CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_CONFIGURATION_TYPES "Release" CACHE STRING "仅 Release" FORCE)
endif()

option(SIMPLELLMAPI_BUILD_UI   "编译 SDL3 + Dear ImGui 界面（SimpleLLMAPI-UI）" OFF)
option(SIMPLELLMAPI_FETCH_DEPS "用 FetchContent 拉取依赖，而不是 vcpkg/find_path" OFF)

# ---------------------------------------------------------------------------
# 编译选项（MSVC 强制 UTF-8）
# ---------------------------------------------------------------------------
add_library(slapi_compile_options INTERFACE)

if(MSVC)
    target_compile_options(slapi_compile_options INTERFACE
        /utf-8              # 源码与执行字符集统一 UTF-8，界面中文不乱码
        /Zc:__cplusplus     # 让 __cplusplus 报告真实标准版本
        /permissive-        # 严格符合标准
        /W4
        /EHsc
        /MP                 # 并行编译
    )
    target_compile_definitions(slapi_compile_options INTERFACE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0601
    )
else()
    target_compile_options(slapi_compile_options INTERFACE
        -Wall -Wextra -Wpedantic
        -fno-omit-frame-pointer
    )
endif()

target_compile_definitions(slapi_compile_options INTERFACE
    FMT_HEADER_ONLY=1
    ASIO_STANDALONE=1
)

# ---------------------------------------------------------------------------
# 依赖
# ---------------------------------------------------------------------------
find_package(CURL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

if(SIMPLELLMAPI_FETCH_DEPS)
    include(FetchContent)
    set(FETCHCONTENT_QUIET OFF)

    FetchContent_Declare(asio
        GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
        GIT_TAG        asio-1-30-2
        GIT_SHALLOW    TRUE)
    FetchContent_Declare(tomlplusplus
        GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
        GIT_TAG        v3.4.0
        GIT_SHALLOW    TRUE)
    FetchContent_Declare(fmt
        GIT_REPOSITORY https://github.com/fmtlib/fmt.git
        GIT_TAG        10.2.1
        GIT_SHALLOW    TRUE)

    # 三个依赖都是 header-only，只解包不 add_subdirectory，避免多余编译。
    foreach(dep asio tomlplusplus fmt)
        FetchContent_GetProperties(${dep})
        if(NOT ${dep}_POPULATED)
            FetchContent_Populate(${dep})
        endif()
    endforeach()

    set(ASIO_INCLUDE_DIR   "${asio_SOURCE_DIR}/asio/include")
    set(TOMLPP_INCLUDE_DIR "${tomlplusplus_SOURCE_DIR}/include")
    set(FMT_INCLUDE_DIR    "${fmt_SOURCE_DIR}/include")
else()
    find_path(ASIO_INCLUDE_DIR NAMES asio.hpp
        DOC "Asio 头文件目录（vcpkg: asio）")
    find_path(TOMLPP_INCLUDE_DIR NAMES toml++/toml.hpp
        DOC "toml++ 头文件目录（vcpkg: tomlplusplus）")
    find_path(FMT_INCLUDE_DIR NAMES fmt/format.h
        DOC "fmt 头文件目录（vcpkg: fmt）")
endif()

foreach(v ASIO_INCLUDE_DIR TOMLPP_INCLUDE_DIR FMT_INCLUDE_DIR)
    if(NOT ${v})
        message(FATAL_ERROR "${v} 未找到。Windows 请用 vcpkg 安装依赖，"
                            "或加 -DSIMPLELLMAPI_FETCH_DEPS=ON。")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# 核心（无界面）
# ---------------------------------------------------------------------------
add_executable(simplellmapi
    src/main.cpp
    src/common/json.cpp
    src/common/log.cpp
    src/common/tokens.cpp
    src/config/config.cpp
    src/http/request.cpp
    src/http/response.cpp
    src/http/server.cpp
    src/proxy/upstream.cpp
    src/proxy/catalog.cpp
    src/route/router.cpp
    src/app/agent.cpp
    src/store/store.cpp
    src/store/importer.cpp
)

target_compile_definitions(simplellmapi PRIVATE
    SIMPLELLMAPI_VERSION="${PROJECT_VERSION}"
)

target_include_directories(simplellmapi PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${ASIO_INCLUDE_DIR}
    ${TOMLPP_INCLUDE_DIR}
    ${FMT_INCLUDE_DIR}
)

target_link_libraries(simplellmapi PRIVATE
    CURL::libcurl
    SQLite::SQLite3
    Threads::Threads
    slapi_compile_options
)

if(WIN32)
    # Asio 在 Windows 上走 IOCP
    target_link_libraries(simplellmapi PRIVATE ws2_32 mswsock)
endif()

set_target_properties(simplellmapi PROPERTIES
    OUTPUT_NAME "SimpleLLMAPI"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# ---------------------------------------------------------------------------
# 界面（SDL3 + Dear ImGui 控制台）
# ---------------------------------------------------------------------------
if(SIMPLELLMAPI_BUILD_UI)
    find_package(SDL3 CONFIG REQUIRED)
    find_package(imgui CONFIG REQUIRED)

    add_executable(simplellmapi_ui WIN32 src/ui/main_ui.cpp)
    target_include_directories(simplellmapi_ui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(simplellmapi_ui PRIVATE
        SDL3::SDL3
        imgui::imgui
        CURL::libcurl
        slapi_compile_options
    )
    set_target_properties(simplellmapi_ui PROPERTIES
        OUTPUT_NAME "SimpleLLMAPI-UI"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
endif()

# ---------------------------------------------------------------------------
# 安装 / 打包（自动收集运行时 DLL）
# ---------------------------------------------------------------------------
if(WIN32)
    install(TARGETS simplellmapi
        RUNTIME_DEPENDENCY_SET slapi_runtime
        RUNTIME DESTINATION .)

    # 把 libcurl / SDL3 等运行时 DLL 一并收集进发布目录，排除系统组件。
    #
    # 排除正则必须匹配 Windows 真实的目录名大小写（System32 / WinSxS）：
    # 写成小写时正则匹配不上，kernel32.dll、ws2_32.dll、advapi32.dll 这些
    # 系统 DLL 会被原样打进发布目录。
    install(RUNTIME_DEPENDENCY_SET slapi_runtime
        PRE_EXCLUDE_REGEXES
            "api-ms-win-.*" "ext-ms-.*"
        POST_EXCLUDE_REGEXES
            ".*[/\\\\][Ww]indows[/\\\\].*"
            ".*[/\\\\][Ss]ysWOW64[/\\\\].*"
        DESTINATION .)

    # 界面版一起打包：SDL3.dll 这类界面依赖单独收一套。
    if(SIMPLELLMAPI_BUILD_UI)
        install(TARGETS simplellmapi_ui
            RUNTIME_DEPENDENCY_SET slapi_ui_runtime
            RUNTIME DESTINATION .)
        install(RUNTIME_DEPENDENCY_SET slapi_ui_runtime
            PRE_EXCLUDE_REGEXES
                "api-ms-win-.*" "ext-ms-.*"
            POST_EXCLUDE_REGEXES
                ".*[/\\\\][Ww]indows[/\\\\].*"
                ".*[/\\\\][Ss]ysWOW64[/\\\\].*"
            DESTINATION .)
    endif()

    # MSVC 运行时（msvcp140 / vcruntime140…）在上面被一并排除了，
    # 这里从 VS 的 redist 目录单独补上，保证目标机没装 VC++ 运行库也能跑。
    # SKIP=ON 是为了关掉模块自带的安装规则（否则会在 bin/ 下多装一份）。
    if(MSVC)
        set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP ON)
        include(InstallRequiredSystemLibraries)
        if(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
            install(FILES ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} DESTINATION .)
        endif()
    endif()
else()
    install(TARGETS simplellmapi RUNTIME DESTINATION .)
    if(SIMPLELLMAPI_BUILD_UI)
        install(TARGETS simplellmapi_ui RUNTIME DESTINATION .)
    endif()
endif()

install(FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
    ${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md
    ${CMAKE_CURRENT_SOURCE_DIR}/config/simplellmapi.example.toml
    DESTINATION .)
