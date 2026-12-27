cmake_minimum_required(VERSION 3.19)
set(TARGET effect)
set(PUBLIC_HDR_DIR include)
set(PRIVATE_HDR_DIR src)
set(SRC_DIR src)

# ==================================================================================================
# Sources and headers
# ==================================================================================================

set(PUBLIC_HDRS
    include/coral/effect/CompletionToken.h
    include/coral/effect/EffectColorConversion.h
    include/coral/effect/EffectEngine.h
    include/coral/effect/EffectFrame.h
    include/coral/effect/EffectInputNode.h
    include/coral/effect/EffectNode.h
    include/coral/effect/EffectOutputNode.h
    include/coral/effect/EffectPassNode.h
    include/coral/effect/EffectShader.h
    include/coral/effect/EffectTexture.h
    include/coral/effect/EffectTypes.h
    include/coral/effect/Fence.h
    include/coral/effect/ExternalTextureInputNode.h
    include/coral/effect/ImageInputNode.h
    include/coral/effect/NullOutputNode.h
    include/coral/effect/PixelBufferView.h
    include/coral/effect/ReadbackOutputNode.h
    include/coral/effect/TestPatternInputNode.h
    include/coral/effect/TextureOutputNode.h
    include/coral/effect/VideoFrameInputNode.h
)

set(PRIVATE_HDRS
    src/effect/EffectExecutor.h
    src/effect/EffectInternal.h
    src/effect/EffectRenderCore.h
    src/effect/ShaderCacheWatch.h
)

set(SRCS
    src/EffectEngine.cpp
    src/EffectFrame.cpp
    src/EffectInputNode.cpp
    src/EffectNode.cpp
    src/EffectOutputNode.cpp
    src/EffectPassNode.cpp
    src/ExternalTextureInputNode.cpp
    src/Fence.cpp
    src/ImageInputNode.cpp
    src/NullOutputNode.cpp
    src/ReadbackOutputNode.cpp
    src/TestPatternInputNode.cpp
    src/TextureOutputNode.cpp
    src/VideoFrameInputNode.cpp
    src/effect/EffectExecutor.cpp
    src/effect/EffectGraph.cpp
    src/effect/EffectProgram.cpp
    src/effect/EffectRenderCore.cpp
    src/effect/ShaderCacheWatch.cpp
    src/effect/ShaderCompilePool.cpp
    src/effect/EffectSnapshot.cpp
    src/effect/EffectTexture.cpp
    src/effect/EffectTypes.cpp
)

# ==================================================================================================
# Includes & target definition
# ==================================================================================================
add_library(${TARGET} OBJECT ${PUBLIC_HDRS} ${PRIVATE_HDRS} ${SRCS})

# MSVC + Ninja on a localized toolchain records no header dependencies at all: ninja matches cl's
# `/showIncludes` lines against the `msvc_deps_prefix` CMake writes, CMake writes it as UTF-8 and cl emits the
# system code page, so nothing matches and every object ends up with `#deps 0` (check any with
# `ninja -t deps <object>`). A header change then rebuilds nothing, and the stale objects present themselves as
# runtime bugs - which has already happened twice here (a vtable layout mismatch and a config-struct field
# shift). Object dependencies by hand are coarse - any header in this library rebuilds it - but they are correct,
# and only where the compiler's own deps are known to be broken.
if (MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
  set(_coral_header_deps "")
  foreach (_header IN LISTS PUBLIC_HDRS PRIVATE_HDRS)
    # `OBJECT_DEPENDS` resolves against the build directory, so these have to be absolute.
    get_filename_component(_coral_header "${_header}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND _coral_header_deps "${_coral_header}")
  endforeach ()
  set_source_files_properties(${SRCS} PROPERTIES OBJECT_DEPENDS "${_coral_header_deps}")
endif ()

target_include_directories(${TARGET}
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}>
    PUBLIC $<INSTALL_INTERFACE:include>
    PRIVATE ${PRIVATE_HDR_DIR} ${SRC_DIR} ${SRC_DIR}/effect
)
set_target_properties(${TARGET} PROPERTIES FOLDER Libs)

# The sources carry comments in more than one language. MSVC otherwise decodes them using the system code page,
# which warns (C4819) and can mis-read multi-byte characters in a comment.
if (MSVC)
  target_compile_options(${TARGET} PRIVATE /utf-8)
endif ()

# ==================================================================================================
# Dependencies
# ==================================================================================================
# The public headers include only the standard library; the implementation reaches the RHI through
# the framework's headers, whose include roots are added here directly. Naming `coral-graphics` would
# make the dependency a cycle: the framework links these objects into itself, so the objects cannot
# link the framework back. The include roots are the same ones the framework target publishes, so the
# effect sources see exactly what a consumer of the installed package sees.
# PUBLIC rather than PRIVATE: the platform nodes link this object library (`effect_win` and friends)
# and therefore inherit these roots, exactly as they used to inherit them from the framework target.
target_include_directories(${TARGET} PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../libs/backend/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../libs/geometry/include
)
target_link_libraries(${TARGET} PUBLIC coral-core)
target_link_libraries(${TARGET} PRIVATE minilog yuv)

# ==================================================================================================
# Android platform target
# ==================================================================================================
# The core `effect` target names no platform type. Android's input and output nodes live in their own
# static library so an application that does not render to an `ANativeWindow` never links the NDK surface
# libraries - and so the Android-specific code cannot leak into the core's include graph.
if (ANDROID)
  add_library(effect_android OBJECT
      include/coral/effect/platform/android/AndroidSurfaceOutputNode.h
      include/coral/effect/platform/android/AndroidHardwareBufferOutputNode.h
      include/coral/effect/platform/android/AndroidSurfaceTextureInputNode.h
      include/coral/effect/platform/android/AndroidHardwareBuffer.h
      include/coral/effect/platform/android/AndroidHardwareBufferInputNode.h
      src/platform/android/AndroidSurfaceOutputNode.cpp
      src/platform/android/AndroidHardwareBufferOutputNode.cpp
      src/platform/android/AndroidSurfaceTextureInputNode.cpp
      src/platform/android/AndroidHardwareBuffer.cpp
      src/platform/android/AndroidHardwareBufferInputNode.cpp
  )
  target_include_directories(effect_android
      PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}>
      PUBLIC $<INSTALL_INTERFACE:include>
      # The platform nodes implement the internal InputRuntime/OutputRuntime interfaces, so this target
      # sees `src/`; a platform target is part of this library, not a consumer of it.
      PRIVATE ${PRIVATE_HDR_DIR} ${SRC_DIR} ${SRC_DIR}/effect
  )
  target_link_libraries(effect_android PUBLIC ${TARGET} android log EGL)
  # The platform target is compiled before/without inheriting the backend's PRIVATE interface
  # definitions. Its AndroidHardwareBufferOutputNode must see the actual capability value; an
  # undefined macro reads as false and silently disables the Vulkan writeback path.
  if (TARGET backend)
    get_target_property(_coral_backend_definitions backend INTERFACE_COMPILE_DEFINITIONS)
    if (_coral_backend_definitions MATCHES "CORAL_BACKEND_HAS_VULKAN=1")
      target_compile_definitions(effect_android PRIVATE CORAL_BACKEND_HAS_VULKAN=1)
    else ()
      target_compile_definitions(effect_android PRIVATE CORAL_BACKEND_HAS_VULKAN=0)
    endif ()
  endif ()
  set_target_properties(effect_android PROPERTIES FOLDER Libs)
endif ()

# ==================================================================================================
# Windows platform target
# ==================================================================================================
if (WIN32 AND NOT ANDROID)
  add_library(effect_win OBJECT
      include/coral/effect/platform/win/WindowsD3D11InputNode.h
      include/coral/effect/platform/win/WindowsD3D11EncoderOutputNode.h
      include/coral/effect/platform/win/WindowsSwapChainOutputNode.h
      src/platform/gl/GlExternalTexture.cpp
      src/platform/vulkan/VulkanExternalTexture.cpp
      include/coral/effect/platform/vulkan/VulkanExternalTexture.h
      include/coral/effect/platform/gl/GlExternalTexture.h
      src/platform/win/WindowsD3D11InputNode.cpp
      src/platform/win/WindowsD3D11EncoderOutputNode.cpp
      src/platform/win/WindowsSwapChainOutputNode.cpp
  )
  target_include_directories(effect_win
      PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}>
      PUBLIC $<INSTALL_INTERFACE:include>
      PRIVATE ${PRIVATE_HDR_DIR} ${SRC_DIR} ${SRC_DIR}/effect
  )
  target_link_libraries(effect_win PUBLIC ${TARGET} user32 gdi32 d3d11 dxgi d3dcompiler PRIVATE minilog)
  set_target_properties(effect_win PROPERTIES FOLDER Libs)
endif ()

# ==================================================================================================
# Apple platform target
# ==================================================================================================
# An IOSurface is the Apple zero-copy frame object: a decoder, a camera, a `CVPixelBuffer`, or another
# renderer hands one over and the engine samples/writes it in place. The nodes live in their own target for
# the same reason the Android and Windows ones do: the core `effect` target names no platform type, and an
# application that never touches an IOSurface does not link the platform frameworks.
#
# The implementation is Objective-C++ because Core Video (the iOS OpenGL bridge) and IOSurface are
# Objective-C-visible frameworks; the macOS CGL path lives in the same file behind a target conditional.
if (APPLE)
  add_library(effect_apple OBJECT
      include/coral/effect/platform/apple/AppleIOSurfaceDeviceTransfer.h
      include/coral/effect/platform/apple/AppleIOSurfaceInputNode.h
      include/coral/effect/platform/apple/AppleIOSurfaceOutputNode.h
      include/coral/effect/platform/apple/AppleViewOutputNode.h
      include/coral/effect/platform/apple/AppleLayerOutputNode.h
      src/platform/apple/AppleIOSurfaceGL.h
      src/platform/apple/AppleIOSurfaceGL.mm
      src/platform/apple/AppleIOSurfaceDeviceTransfer.mm
      src/platform/apple/AppleIOSurfaceInputNode.mm
      src/platform/apple/AppleIOSurfaceOutputNode.mm
      src/platform/apple/AppleViewOutputNode.mm
  )
  target_include_directories(effect_apple
      PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}>
      PUBLIC $<INSTALL_INTERFACE:include>
      # The platform nodes implement the internal InputRuntime/OutputRuntime interfaces, so this target
      # sees `src/`.
      PRIVATE ${PRIVATE_HDR_DIR} ${SRC_DIR} ${SRC_DIR}/effect
  )
  find_library(IOSURFACE_FRAMEWORK IOSurface REQUIRED)
  find_library(COREVIDEO_FRAMEWORK CoreVideo REQUIRED)
  find_library(QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
  find_library(COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
  find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
  target_link_libraries(effect_apple PUBLIC ${TARGET}
      $<BUILD_INTERFACE:${IOSURFACE_FRAMEWORK}>
      $<BUILD_INTERFACE:${QUARTZCORE_FRAMEWORK}>
      $<BUILD_INTERFACE:${COREGRAPHICS_FRAMEWORK}>
      $<BUILD_INTERFACE:${FOUNDATION_FRAMEWORK}>)
  # Core Video is only reached on iOS (CVOpenGLESTextureCache); linking it on macOS too keeps the target's
  # dependency list one list rather than a per-platform conditional the build would have to keep in sync.
  target_link_libraries(effect_apple PRIVATE $<BUILD_INTERFACE:${COREVIDEO_FRAMEWORK}> minilog)
  # `AppleViewOutputNode` resolves NSView/UIView targets. AppKit is the macOS framework; UIKit is
  # already part of an iOS application link, but naming it keeps a standalone object link honest.
  if (NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
    target_link_libraries(effect_apple PUBLIC $<BUILD_INTERFACE:${APPKIT_FRAMEWORK}>)
  else ()
    find_library(UIKIT_FRAMEWORK UIKit REQUIRED)
    target_link_libraries(effect_apple PUBLIC $<BUILD_INTERFACE:${UIKIT_FRAMEWORK}>)
  endif ()
  set_source_files_properties(src/platform/apple/AppleViewOutputNode.mm
      PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  set_target_properties(effect_apple PROPERTIES FOLDER Libs)
endif ()

# ==================================================================================================
# Linux X11 and Wayland platform targets
# ==================================================================================================
if (LINUX)
  # X11 and Wayland are alternative window systems, exactly as they are for CoralUI's Linux window
  # backends: the X11 node is built when its development headers are present, the Wayland node when
  # pkg-config finds the client libraries, and either one is enough for the effect engine (the
  # graphics facade links effect_x11 first when both exist). Neither is required for a headless
  # build - CI, a minimal container and the offscreen raster tests have no window system at all.
  # Requiring either package failed the whole configure, application included, on a dependency the
  # product only uses on that particular desktop.
  find_package(X11 QUIET)
  if (X11_FOUND)
    add_library(effect_x11 OBJECT
        include/coral/effect/platform/linux/LinuxX11OutputNode.h
        src/platform/linux/LinuxX11OutputNode.cpp
    )
    target_include_directories(effect_x11
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}>
        PUBLIC $<INSTALL_INTERFACE:include>
        PRIVATE ${PRIVATE_HDR_DIR} ${SRC_DIR} ${SRC_DIR}/effect ${X11_INCLUDE_DIR}
    )
    target_link_libraries(effect_x11 PUBLIC ${TARGET} ${X11_LIBRARIES})
    set_target_properties(effect_x11 PROPERTIES FOLDER Libs)
  else ()
    message(STATUS
        "CoralGraphics: X11 development files not found; the effect X11 output node is off")
  endif ()

  # The Wayland presentation node needs libwayland-client/libwayland-egl and their headers. A
  # workstation without them (the common case: X11 headers only) presents through X11/XWayland;
  # a Wayland-only desktop builds this node instead.
  find_package(PkgConfig QUIET)
  if (PkgConfig_FOUND)
    pkg_check_modules(WAYLAND QUIET wayland-client wayland-egl)
  endif ()
  if (WAYLAND_FOUND)
    add_library(effect_wayland OBJECT
        include/coral/effect/platform/linux/LinuxWaylandOutputNode.h
        src/platform/linux/LinuxWaylandOutputNode.cpp
    )
    target_include_directories(effect_wayland
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}>
        PUBLIC $<INSTALL_INTERFACE:include>
        PRIVATE ${PRIVATE_HDR_DIR} ${SRC_DIR} ${SRC_DIR}/effect ${WAYLAND_INCLUDE_DIRS}
    )
    target_link_libraries(effect_wayland PUBLIC ${TARGET} ${WAYLAND_LIBRARIES})
    set_target_properties(effect_wayland PROPERTIES FOLDER Libs)
  else ()
    message(STATUS
        "CoralGraphics: wayland-client/wayland-egl not found; the effect Wayland output node is off")
  endif ()
endif ()

# ==================================================================================================
# Installation
# ==================================================================================================
# effect is an object library merged into `coral-graphics`.
# Platform headers belong to their platform target, not to a book build that happens to share the tree.
install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET} DESTINATION include/coral PATTERN "platform" EXCLUDE)
if (ANDROID)
  
  install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET}/platform/android
      DESTINATION include/coral/${TARGET}/platform)
endif ()
if (WIN32 AND NOT ANDROID)
  
  install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET}/platform/win
      DESTINATION include/coral/${TARGET}/platform)
endif ()
if (APPLE)
  
  install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET}/platform/apple
      DESTINATION include/coral/${TARGET}/platform)
endif ()
if (LINUX)
  
  install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET}/platform/x11
      DESTINATION include/coral/${TARGET}/platform)
  install(DIRECTORY ${PUBLIC_HDR_DIR}/coral/${TARGET}/platform/wayland
      DESTINATION include/coral/${TARGET}/platform)
endif ()

# ==================================================================================================
# Public header boundary
# ==================================================================================================
# One translation unit per installed header, so a header that only compiles behind another header's
# includes fails here rather than in a client. Generated rather than checked in because the list is the
# `PUBLIC_HDRS` list above, and a check-in copy would drift from it.
set(HEADER_CHECK_SRCS)
set(HEADER_CHECK_DIR "${CMAKE_CURRENT_BINARY_DIR}/header_check")
foreach (header IN LISTS PUBLIC_HDRS)
  get_filename_component(header_name "${header}" NAME_WE)
  set(source "${HEADER_CHECK_DIR}/${header_name}.cpp")
  file(WRITE "${source}" "#include <coral/effect/${header_name}.h>\n\nint main() { return 0; }\n")
  list(APPEND HEADER_CHECK_SRCS "${source}")
endforeach ()
add_library(${TARGET}_header_check STATIC ${HEADER_CHECK_SRCS})
target_link_libraries(${TARGET}_header_check PRIVATE ${TARGET})
set_target_properties(${TARGET}_header_check PROPERTIES FOLDER Tests)
if (MSVC)
  target_compile_options(${TARGET}_header_check PRIVATE /utf-8)
endif ()

# ==================================================================================================
# Test and benchmark
# ==================================================================================================
# The graph and snapshot tests need no GPU; the GPU cases are inside the suite and skip themselves when no
# device can be brought up. Everything here is host-only because the test binary links gtest and the host's
# graphics stack. The demos are in the root examples/ project, which links this module as a client.
if (CORAL_BUILD_TESTS)
  enable_testing()

  add_executable(test_${TARGET}
      tests/test_main.cpp
      tests/CrashReport.cpp
      tests/test_DeviceLoss.cpp
      tests/test_EffectGraph.cpp
      tests/test_EffectNativeTexture.cpp
      tests/test_ExternalDevice.cpp
      tests/test_SdfText.cpp
      tests/test_EffectPipeline.cpp
      tests/test_PublicHeaders.cpp
      tests/test_ShaderCache.cpp
      tests/test_VideoFrameColor.cpp
  )
  target_link_libraries(test_${TARGET} PRIVATE coral-graphics gtest)
  # The injected DeviceLost test implements an internal OutputRuntime; only the test target sees src/.
  target_include_directories(test_${TARGET} PRIVATE ${SRC_DIR} ${SRC_DIR}/effect ${CMAKE_CURRENT_SOURCE_DIR}/include)
  set_target_properties(test_${TARGET} PROPERTIES FOLDER Tests)

  # The test sources subclass the engine's internal interfaces, so they need the same header dependencies the
  # library gets above - and they are not in ${SRCS}, which is exactly how a vtable mismatch survived a rebuild
  # and crashed `DeviceLoss.ContinuousModeRecoversOnTheRenderThread` in `consume`.
  if (MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    get_target_property(_coral_test_sources test_${TARGET} SOURCES)
    set(_coral_test_deps "")
    foreach (_header IN LISTS PUBLIC_HDRS PRIVATE_HDRS)
      get_filename_component(_coral_header "${_header}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
      list(APPEND _coral_test_deps "${_coral_header}")
    endforeach ()
    file(GLOB_RECURSE _coral_backend_headers CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/../libs/backend/include/coral/backend/*.h")
    list(APPEND _coral_test_deps ${_coral_backend_headers})
    set_source_files_properties(${_coral_test_sources} PROPERTIES OBJECT_DEPENDS "${_coral_test_deps}")
  endif ()

  add_test(NAME test_${TARGET} COMMAND test_${TARGET})

  # The installed headers must not name the RHI. Done as a CTest so it runs with the rest of the suite and
  # fails a build that leaks a `backend::` type into an include a client can see.
  add_test(NAME effect_public_header_boundary
      COMMAND ${CMAKE_COMMAND}
      -DHEADER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/${PUBLIC_HDR_DIR}/coral/${TARGET}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_public_headers.cmake
  )

  if (MSVC)
    target_compile_options(test_${TARGET} PRIVATE /utf-8 /W3)
  else ()
    target_compile_options(test_${TARGET} PRIVATE -Wall -Wextra -Wno-unused-parameter)
  endif ()

  if (WIN32 AND TARGET effect_win)
    target_sources(test_${TARGET} PRIVATE tests/test_WindowsD3D11Input.cpp tests/test_WindowsDirectSurface.cpp tests/test_GlOverlay.cpp)
    target_link_libraries(test_${TARGET} PRIVATE effect_win d3d11 dxgi opengl32)
    # The crash handler symbolizes stacks with dbghelp; only the Windows test binary needs it.
    target_link_libraries(test_${TARGET} PRIVATE dbghelp)
  endif ()

  # The IOSurface tests create a real surface, feed it to the engine and read it back, so they link the
  # platform target. They are host-only: the suite runs on macOS, and the Apple nodes compile for the iOS
  # cross build without the test binary there.
  if (APPLE AND TARGET effect_apple)
    # The bridge in `AppleIOSurfaceGL.mm` calls CGL and desktop GL directly; `effect_apple` is an object
    # library, so its OWN OpenGL use does not reach the executable's link line through it.
    find_library(OPENGL_FRAMEWORK OpenGL REQUIRED)
    target_sources(test_${TARGET} PRIVATE tests/test_AppleIOSurface.cpp)
    target_link_libraries(test_${TARGET} PRIVATE effect_apple ${OPENGL_FRAMEWORK})
  endif ()

  # The header-level benchmark stays with the module: it measures the engine itself rather than
  # demonstrating it, and the example project builds its own user-facing benchmark from the public API.
  # Manual soak for the Apple IOSurface nodes and the render thread's per-frame memory. Run it after a
  # change to the engine loop, the input/output runtime or the Metal backend, and watch the printed
  # footprint slope. Not a ctest: a 100k-frame run is minutes, not a gate.
  add_executable(effect_soak benchmarks/effect_soak.cpp)
  target_include_directories(effect_soak PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(effect_soak PRIVATE coral-graphics)
  if (APPLE)
    find_library(IOSURFACE_FRAMEWORK IOSurface REQUIRED)
    find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(effect_soak PRIVATE ${IOSURFACE_FRAMEWORK} ${COREFOUNDATION_FRAMEWORK})
  endif ()
  set_target_properties(effect_soak PROPERTIES FOLDER Benchmarks)

  add_executable(effect_hdr_benchmark benchmarks/effect_hdr_benchmark.cpp)
# The benchmark includes the effect public headers directly; the framework target does not publish the
# effect include root, because effect is merged into the archive rather than part of the facade.
target_include_directories(effect_hdr_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(effect_hdr_benchmark PRIVATE coral-graphics benchmark benchmark_main)
  set_target_properties(effect_hdr_benchmark PROPERTIES
      FOLDER Tests
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
  )
endif ()
