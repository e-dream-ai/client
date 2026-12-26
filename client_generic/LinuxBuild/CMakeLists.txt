cmake_minimum_required(VERSION 3.20)
project(infinidream LANGUAGES C CXX)

# Suppress deprecated FindBoost warning on CMake 3.30+
if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# Stage build: api-stage.infinidream.ai, stage web links, and a separate data
# folder (~/.config/infinidream-stage). Use its own build tree, e.g.
#   cmake -B build-stage -DINFINIDREAM_STAGE=ON
# ---------------------------------------------------------------------------
option(INFINIDREAM_STAGE "Build against the stage backend" OFF)
if(INFINIDREAM_STAGE)
    add_compile_definitions(STAGE)
    message(STATUS "Stage build — api-stage.infinidream.ai, ~/.config/infinidream-stage")
endif()

# ---------------------------------------------------------------------------
# Sanitized build for the mock-server tests (#871). Debug, in its own tree,
# never for a release:
#   cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DINFINIDREAM_SANITIZE=asan
#   cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DINFINIDREAM_SANITIZE=tsan
# asan is AddressSanitizer + UndefinedBehaviorSanitizer (LeakSanitizer comes
# with ASan on Linux); tsan is ThreadSanitizer, which can't be combined with them.
# ---------------------------------------------------------------------------
set(INFINIDREAM_SANITIZE "" CACHE STRING "Sanitizer for test builds: asan, tsan or empty")
set_property(CACHE INFINIDREAM_SANITIZE PROPERTY STRINGS "" asan tsan)
if(INFINIDREAM_SANITIZE STREQUAL "asan")
    set(_sanitize_flags -fsanitize=address,undefined -fno-omit-frame-pointer)
elseif(INFINIDREAM_SANITIZE STREQUAL "tsan")
    set(_sanitize_flags -fsanitize=thread -fno-omit-frame-pointer)
elseif(NOT INFINIDREAM_SANITIZE STREQUAL "")
    message(FATAL_ERROR "INFINIDREAM_SANITIZE must be asan, tsan or empty, not '${INFINIDREAM_SANITIZE}'")
endif()
if(INFINIDREAM_SANITIZE)
    add_compile_options(${_sanitize_flags})
    add_link_options(${_sanitize_flags})
    message(STATUS "Sanitized build: ${INFINIDREAM_SANITIZE} (${_sanitize_flags})")
endif()

# ---------------------------------------------------------------------------
# Compile definitions
# ---------------------------------------------------------------------------
add_compile_definitions(
    LINUX_GNU
    BOOST_FILESYSTEM_VERSION=3
    BOOST_NETWORK_ENABLE_HTTPS
    OPENSSL_NO_ERR
    "SHAREDIR=\"./\""
    $<$<CONFIG:Debug>:DEBUG>
    $<$<CONFIG:Release>:NDEBUG>
)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(ENABLE_WAYLAND "Enable Wayland backend" ON)
option(ENABLE_X11 "Enable X11 backend" ON)
option(ENABLE_LIBDECOR "Enable libdecor client-side decorations (requires Wayland)" ON)

if(ENABLE_LIBDECOR AND NOT ENABLE_WAYLAND)
    message(FATAL_ERROR "ENABLE_LIBDECOR requires ENABLE_WAYLAND=ON")
endif()
if(NOT ENABLE_WAYLAND AND NOT ENABLE_X11)
    message(FATAL_ERROR "At least one of ENABLE_WAYLAND or ENABLE_X11 must be ON")
endif()

# ---------------------------------------------------------------------------
# Find required packages
# ---------------------------------------------------------------------------
find_package(Vulkan REQUIRED)
if(ENABLE_X11)
    find_package(X11 REQUIRED)
    add_compile_definitions(HAVE_X11)
endif()
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

# Boost — filesystem + thread (boost_system is header-only since 1.69)
find_package(Boost REQUIRED COMPONENTS filesystem thread log log_setup json)

# Debian/Ubuntu build Boost with ICU, so their static CMake configs add
# icudata/icui18n/icuuc to Boost::log, Boost::log_setup and Boost::regex, and
# the link fails without libicu-dev (#738). None of those three libraries
# reference ICU (Boost.Regex's ICU support is header-only), so drop the entries
# from them only, instead of linking or bundling ICU. Libraries that do use ICU,
# such as Boost.Locale, keep it.
if(Boost_USE_STATIC_LIBS)
    foreach(_target IN ITEMS Boost::log Boost::log_setup Boost::regex)
        if(NOT TARGET ${_target})
            continue()
        endif()
        get_target_property(_libs ${_target} INTERFACE_LINK_LIBRARIES)
        if(_libs AND _libs MATCHES "icu(data|i18n|uc)")
            # Handles plain entries and "$<$<CONFIG:release>:icudata;...>".
            string(REGEX REPLACE "icu(data|i18n|uc);?" "" _libs "${_libs}")
            set_target_properties(${_target} PROPERTIES INTERFACE_LINK_LIBRARIES "${_libs}")
            message(STATUS "Dropped unused ICU link dependency from ${_target}")
        endif()
    endforeach()
endif()

# FFmpeg — try pkg-config first, then manual paths
find_package(PkgConfig)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(FFMPEG REQUIRED
        libavcodec
        libavformat
        libavutil
        libswscale
    )
endif()

# Wayland — optional, enables native Wayland surface (VK_KHR_wayland_surface).
# Falls back to X11/XWayland if not found. XScreensaver mode always uses X11.
if(ENABLE_WAYLAND)
    if(NOT PKG_CONFIG_FOUND)
        message(FATAL_ERROR "ENABLE_WAYLAND=ON requires pkg-config")
    endif()
    pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
    pkg_check_modules(WAYLAND_CURSOR REQUIRED wayland-cursor)
    pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
    pkg_check_modules(XKB REQUIRED xkbcommon)
    find_program(WAYLAND_SCANNER wayland-scanner HINTS /usr/bin /usr/local/bin)
    if(NOT WAYLAND_SCANNER)
        message(FATAL_ERROR "ENABLE_WAYLAND=ON requires wayland-scanner")
    endif()
    if(ENABLE_LIBDECOR)
        pkg_check_modules(LIBDECOR REQUIRED libdecor-0)
    endif()

    message(STATUS "Wayland enabled — native Wayland surface enabled")
    pkg_get_variable(WL_PROTOCOLS_DIR wayland-protocols pkgdatadir)
    set(XDG_SHELL_XML "${WL_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")
    add_custom_command(
        OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-protocol.c
                ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-client-protocol.h
        COMMAND ${WAYLAND_SCANNER} private-code
                ${XDG_SHELL_XML} ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-protocol.c
        COMMAND ${WAYLAND_SCANNER} client-header
                ${XDG_SHELL_XML} ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-client-protocol.h
        DEPENDS ${XDG_SHELL_XML}
        COMMENT "Generating xdg-shell protocol bindings"
    )
    set(XDG_DECORATION_XML "${WL_PROTOCOLS_DIR}/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml")
    add_custom_command(
        OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/xdg-decoration-unstable-v1-protocol.c
                ${CMAKE_CURRENT_BINARY_DIR}/xdg-decoration-unstable-v1-client-protocol.h
        COMMAND ${WAYLAND_SCANNER} private-code
                ${XDG_DECORATION_XML} ${CMAKE_CURRENT_BINARY_DIR}/xdg-decoration-unstable-v1-protocol.c
        COMMAND ${WAYLAND_SCANNER} client-header
                ${XDG_DECORATION_XML} ${CMAKE_CURRENT_BINARY_DIR}/xdg-decoration-unstable-v1-client-protocol.h
        DEPENDS ${XDG_DECORATION_XML}
        COMMENT "Generating xdg-decoration protocol bindings"
    )
    # Fractional scaling (render at the monitor's real resolution at e.g. 133%,
    # instead of the compositor enlarging a smaller frame). fractional-scale-v1
    # is in wayland-protocols >= 1.31; older ones (Ubuntu 22.04) build without it.
    set(FRACTIONAL_SCALE_XML "${WL_PROTOCOLS_DIR}/staging/fractional-scale/fractional-scale-v1.xml")
    set(VIEWPORTER_XML "${WL_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml")
    if(EXISTS ${FRACTIONAL_SCALE_XML} AND EXISTS ${VIEWPORTER_XML})
        set(HAVE_WP_FRACTIONAL_SCALE ON)
        foreach(proto_name_xml "fractional-scale-v1;${FRACTIONAL_SCALE_XML}"
                               "viewporter;${VIEWPORTER_XML}")
            list(GET proto_name_xml 0 proto_name)
            list(GET proto_name_xml 1 proto_xml)
            add_custom_command(
                OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/${proto_name}-protocol.c
                        ${CMAKE_CURRENT_BINARY_DIR}/${proto_name}-client-protocol.h
                COMMAND ${WAYLAND_SCANNER} private-code
                        ${proto_xml} ${CMAKE_CURRENT_BINARY_DIR}/${proto_name}-protocol.c
                COMMAND ${WAYLAND_SCANNER} client-header
                        ${proto_xml} ${CMAKE_CURRENT_BINARY_DIR}/${proto_name}-client-protocol.h
                DEPENDS ${proto_xml}
                COMMENT "Generating ${proto_name} protocol bindings"
            )
        endforeach()
        add_compile_definitions(HAVE_WP_FRACTIONAL_SCALE)
        message(STATUS "Wayland fractional-scale-v1 found — fractional scaling enabled")
    else()
        message(STATUS "Wayland fractional-scale-v1 not found — the compositor scales the window")
    endif()
    add_compile_definitions(HAVE_WAYLAND)
    if(ENABLE_LIBDECOR)
        message(STATUS "libdecor enabled — Wayland client-side decoration fallback enabled")
        add_compile_definitions(HAVE_LIBDECOR)
    else()
        message(STATUS "libdecor disabled")
    endif()
else()
    message(STATUS "Wayland disabled")
endif()

# libpng
find_package(PNG)
if(NOT PNG_FOUND)
    pkg_check_modules(PNG libpng)
endif()

# libcurl
find_package(CURL REQUIRED)

# ---------------------------------------------------------------------------
# Shader compilation (requires glslc from the Vulkan SDK or shaderc)
# ---------------------------------------------------------------------------
find_program(GLSLC glslc HINTS $ENV{VULKAN_SDK}/bin /usr/bin /usr/local/bin)
set(SHADER_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../DisplayOutput/Vulkan/shaders)
set(SHADER_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SHADER_OUT_DIR})

if(GLSLC)
    message(STATUS "Found glslc: ${GLSLC}")
    add_custom_command(
        OUTPUT  ${SHADER_OUT_DIR}/quad.vert.spv
        COMMAND ${GLSLC} -o ${SHADER_OUT_DIR}/quad.vert.spv
                         ${SHADER_SRC_DIR}/quad.vert
        DEPENDS ${SHADER_SRC_DIR}/quad.vert
        COMMENT "Compiling quad.vert → SPIR-V"
    )
    add_custom_command(
        OUTPUT  ${SHADER_OUT_DIR}/quad.frag.spv
        COMMAND ${GLSLC} -o ${SHADER_OUT_DIR}/quad.frag.spv
                         ${SHADER_SRC_DIR}/quad.frag
        DEPENDS ${SHADER_SRC_DIR}/quad.frag
        COMMENT "Compiling quad.frag → SPIR-V"
    )
    add_custom_command(
        OUTPUT  ${SHADER_OUT_DIR}/blend_linear.frag.spv
        COMMAND ${GLSLC} -o ${SHADER_OUT_DIR}/blend_linear.frag.spv
                         ${SHADER_SRC_DIR}/blend_linear.frag
        DEPENDS ${SHADER_SRC_DIR}/blend_linear.frag
        COMMENT "Compiling blend_linear.frag → SPIR-V"
    )
    add_custom_command(
        OUTPUT  ${SHADER_OUT_DIR}/blend_cubic.frag.spv
        COMMAND ${GLSLC} -o ${SHADER_OUT_DIR}/blend_cubic.frag.spv
                         ${SHADER_SRC_DIR}/blend_cubic.frag
        DEPENDS ${SHADER_SRC_DIR}/blend_cubic.frag
        COMMENT "Compiling blend_cubic.frag → SPIR-V"
    )
    add_custom_command(
        OUTPUT  ${SHADER_OUT_DIR}/fullscreen.vert.spv
        COMMAND ${GLSLC} -o ${SHADER_OUT_DIR}/fullscreen.vert.spv
                         ${SHADER_SRC_DIR}/fullscreen.vert
        DEPENDS ${SHADER_SRC_DIR}/fullscreen.vert
        COMMENT "Compiling fullscreen.vert → SPIR-V"
    )
    add_custom_command(
        OUTPUT  ${SHADER_OUT_DIR}/yuv_to_rgb.frag.spv
        COMMAND ${GLSLC} -o ${SHADER_OUT_DIR}/yuv_to_rgb.frag.spv
                         ${SHADER_SRC_DIR}/yuv_to_rgb.frag
        DEPENDS ${SHADER_SRC_DIR}/yuv_to_rgb.frag
        COMMENT "Compiling yuv_to_rgb.frag → SPIR-V"
    )
    add_custom_target(compile_shaders ALL DEPENDS
        ${SHADER_OUT_DIR}/quad.vert.spv
        ${SHADER_OUT_DIR}/quad.frag.spv
        ${SHADER_OUT_DIR}/blend_linear.frag.spv
        ${SHADER_OUT_DIR}/blend_cubic.frag.spv
        ${SHADER_OUT_DIR}/fullscreen.vert.spv
        ${SHADER_OUT_DIR}/yuv_to_rgb.frag.spv
    )
else()
    message(WARNING "glslc not found. Shaders will not be compiled automatically.")
    message(WARNING "Install the Vulkan SDK or run: apt install glslc")
    add_custom_target(compile_shaders)
endif()

# ---------------------------------------------------------------------------
# Source files
# ---------------------------------------------------------------------------

# Path shortcuts
set(BASE    ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(CLIENT  ${BASE}/Client)
set(COMMON  ${BASE}/Common)
set(MATH    ${BASE}/Common/Math)
set(DISPLAY ${BASE}/DisplayOutput)
set(VULKAN  ${BASE}/DisplayOutput/Vulkan)
set(RENDERER ${BASE}/DisplayOutput/Renderer)
set(CDEC    ${BASE}/ContentDecoder)
set(CDOWN   ${BASE}/ContentDownloader)
set(NET     ${BASE}/Networking)
set(STORE   ${BASE}/TupleStorage)
set(LINBLD  ${CMAKE_CURRENT_SOURCE_DIR})

set(SOURCES
    # Entry point
    ${CLIENT}/main.cpp

    # Core client
    ${CLIENT}/Player.cpp
    ${CLIENT}/Hud.cpp
    ${CLIENT}/StringFormat.cpp
    ${CLIENT}/FirstTimeSetupVulkan.cpp
    ${CLIENT}/SettingsDialogVulkan.cpp
    ${CLIENT}/ThemeLinux.cpp

    # Common
    ${COMMON}/AlignedBuffer.cpp
    ${COMMON}/Common.cpp
    ${COMMON}/Exception.cpp
    ${COMMON}/Log.cpp
    ${COMMON}/pool.cpp
    ${MATH}/Rect.cpp

    # Display output — base
    ${DISPLAY}/DisplayOutput.cpp
    ${DISPLAY}/Image.cpp
    ${DISPLAY}/LoadPNG.cpp
    ${DISPLAY}/LoadDDS.cpp

    # Renderer base classes
    ${RENDERER}/Renderer.cpp
    ${RENDERER}/Font.cpp
    ${RENDERER}/Shader.cpp
    ${RENDERER}/Text.cpp
    ${RENDERER}/Texture.cpp
    ${RENDERER}/TextureFlat.cpp

    # Vulkan backend
    ${VULKAN}/DisplayVulkan.cpp
    ${VULKAN}/RendererVulkan.cpp
    ${VULKAN}/TextureFlatVulkan.cpp
    ${VULKAN}/ShaderVulkan.cpp
    ${VULKAN}/FontVulkan.cpp

    # ImGui — compiled directly from the submodule source
    ${BASE}/imgui/imgui.cpp
    ${BASE}/imgui/imgui_draw.cpp
    ${BASE}/imgui/imgui_tables.cpp
    ${BASE}/imgui/imgui_widgets.cpp
    ${BASE}/imgui/backends/imgui_impl_vulkan.cpp

    # Content decoder (ffmpeg)
    ${CDEC}/Clip.cpp
    ${CDEC}/ContentDecoder.cpp

    # Content downloader
    ${CDOWN}/CacheManager.cpp
    ${CDOWN}/ContentDownloader.cpp
    ${CDOWN}/DreamDownloader.cpp
    ${CDOWN}/PathManager.cpp
    ${CDOWN}/PlaylistManager.cpp
    ${CDOWN}/ServerConfig.cpp

    # Networking
    ${NET}/Download.cpp
    ${NET}/EDreamClient.cpp
    ${NET}/Networking.cpp
    ${NET}/ProgressiveHttpStream.cpp
    ${NET}/Upload.cpp
    ${NET}/sio/sio_beast.cpp

    # Storage
    ${STORE}/JSONStorage.cpp
    ${STORE}/storage.cpp

    # Linux platform utilities
    ${LINBLD}/PlatformUtils_Linux.cpp
)

# Append generated Wayland protocol bindings when Wayland is available
if(ENABLE_WAYLAND)
    list(APPEND SOURCES
        ${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-protocol.c
        ${CMAKE_CURRENT_BINARY_DIR}/xdg-decoration-unstable-v1-protocol.c
    )
    if(HAVE_WP_FRACTIONAL_SCALE)
        list(APPEND SOURCES
            ${CMAKE_CURRENT_BINARY_DIR}/fractional-scale-v1-protocol.c
            ${CMAKE_CURRENT_BINARY_DIR}/viewporter-protocol.c
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Executable
# ---------------------------------------------------------------------------
add_executable(infinidream ${SOURCES})
add_dependencies(infinidream compile_shaders)

# ---------------------------------------------------------------------------
# Include directories
# ---------------------------------------------------------------------------
target_include_directories(infinidream PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}           # LinuxBuild (for PlatformUtils_Internal.h)
    ${CLIENT}
    ${COMMON}
    ${MATH}
    ${DISPLAY}
    ${DISPLAY}/Renderer
    ${DISPLAY}/Vulkan
    ${CDEC}
    ${CDOWN}
    ${NET}
    ${STORE}
    ${BASE}                               # client_generic root
    ${BASE}/MacBuild                         # OSD.hpp, etc.
    ${BASE}/libpng/include
    ${NET}/sio
    ${BASE}/boost
    ${VULKAN_INCLUDE_DIRS}
    $<$<BOOL:${ENABLE_X11}>:${X11_INCLUDE_DIR}>
    ${Boost_INCLUDE_DIRS}
    ${OPENSSL_INCLUDE_DIR}
    ${CURL_INCLUDE_DIRS}
    ${FFMPEG_INCLUDE_DIRS}
    ${PNG_INCLUDE_DIRS}
    ${CMAKE_CURRENT_BINARY_DIR}           # generated xdg-shell-client-protocol.h
    ${WAYLAND_CLIENT_INCLUDE_DIRS}
    ${WAYLAND_CURSOR_INCLUDE_DIRS}
    ${LIBDECOR_INCLUDE_DIRS}
    ${XKB_INCLUDE_DIRS}
    ${BASE}/imgui
    ${BASE}/imgui/backends
)

# ---------------------------------------------------------------------------
# Link
# ---------------------------------------------------------------------------
target_link_libraries(infinidream PRIVATE
    Vulkan::Vulkan
    $<$<BOOL:${ENABLE_X11}>:${X11_LIBRARIES}>
    $<$<BOOL:${ENABLE_X11}>:${X11_Xrender_LIB}>
    Threads::Threads
    Boost::filesystem
    Boost::thread
    Boost::log
    Boost::log_setup
    Boost::json
    ${CURL_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    swscale
    ${PNG_LIBRARIES}
    dl
    OpenSSL::SSL
    OpenSSL::Crypto
    $<$<BOOL:${ENABLE_WAYLAND}>:${WAYLAND_CLIENT_LIBRARIES}>
    $<$<BOOL:${ENABLE_WAYLAND}>:${WAYLAND_CURSOR_LIBRARIES}>
    $<$<BOOL:${ENABLE_LIBDECOR}>:${LIBDECOR_LIBRARIES}>
    $<$<BOOL:${ENABLE_WAYLAND}>:${XKB_LIBRARIES}>
)

# ---------------------------------------------------------------------------
# RPATH so the binary finds its .so files without installing
# ---------------------------------------------------------------------------
set_target_properties(infinidream PROPERTIES
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN"
)

# ---------------------------------------------------------------------------
# Copy shaders next to the binary after build
# ---------------------------------------------------------------------------
if(GLSLC)
    add_custom_command(TARGET infinidream POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${SHADER_OUT_DIR}
            $<TARGET_FILE_DIR:infinidream>/shaders
        COMMENT "Copying compiled shaders to binary directory"
    )
endif()

# Copy runtime assets next to the binary
add_custom_command(TARGET infinidream POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${BASE}/Runtime
        $<TARGET_FILE_DIR:infinidream>
    COMMENT "Copying runtime assets to binary directory"
)

# ---------------------------------------------------------------------------
# Generate BuildData.json next to the binary so the version string is correct
# ---------------------------------------------------------------------------
# Regenerated on every build (not just at configure time) so the revision and
# build time are current. -DAPP_VERSION=X.Y.Z sets the version; without it the
# version comes from the latest git tag.
add_custom_target(builddata ALL
    COMMAND ${CMAKE_COMMAND}
        -DAPP_VERSION=${APP_VERSION}
        -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DIN_FILE=${CMAKE_CURRENT_SOURCE_DIR}/BuildData.json.in
        -DOUT_FILE=${CMAKE_CURRENT_BINARY_DIR}/BuildData.json
        -P ${CMAKE_CURRENT_SOURCE_DIR}/GenerateBuildData.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/BuildData.json
    COMMENT "Generating BuildData.json"
    VERBATIM
)
add_dependencies(infinidream builddata)

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
include(GNUInstallDirs)

set(INFINIDREAM_BUNDLE_DIR "${CMAKE_INSTALL_FULL_LIBEXECDIR}/infinidream")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/infinidream.in ${CMAKE_CURRENT_BINARY_DIR}/infinidream-wrapper @ONLY)

install(TARGETS infinidream RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/infinidream)
install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/infinidream-wrapper DESTINATION ${CMAKE_INSTALL_BINDIR} RENAME infinidream)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/BuildData.json DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/infinidream)
install(DIRECTORY ${BASE}/Runtime/ DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/infinidream)
install(DIRECTORY ${SHADER_OUT_DIR}/ DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/infinidream/shaders)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/infinidream.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES ${BASE}/Runtime/logo.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/1024x1024/apps RENAME infinidream.png)
