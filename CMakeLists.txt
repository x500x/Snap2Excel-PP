cmake_minimum_required(VERSION 3.20)
project(Snap2Excel-PP C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Dependencies are vendored under third_party/ (see README.md for how they were produced):
#   third_party/paddle          - Paddle Inference 3.2.2 prebuilt (Windows CPU, VS2019 x64)
#   third_party/opencv5_install - OpenCV 5.0.0 static build (core/geometry/imgproc/imgcodecs)
#   third_party/clipper.{hpp,cpp} - Clipper 6.4.2 (pyclipper's copy, for DB unclip parity)
set(PADDLE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/paddle")
set(OPENCV_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/opencv5_install")
set(PDFIUM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pdfium")
set(LLAMA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/llama")
set(HAS_NATIVE_LLAMA OFF)
if (EXISTS "${LLAMA_ROOT}/include/llama.h" AND EXISTS "${LLAMA_ROOT}/include/mtmd.h" AND
    EXISTS "${LLAMA_ROOT}/lib/llama.lib" AND EXISTS "${LLAMA_ROOT}/lib/mtmd.lib")
  set(HAS_NATIVE_LLAMA ON)
  message(STATUS "Enabling native in-process llama.cpp VLM backend from ${LLAMA_ROOT}")
endif()

# resources/app.rc embeds resources/app.manifest (UTF-8 active code page). Point the
# resource compiler at the resources dir so it can find the manifest, and link the exes
# with /MANIFEST:NO so that embedded manifest is the only one (the linker would otherwise
# generate a second, conflicting manifest).
if (MSVC)
  set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} /I \"${CMAKE_CURRENT_SOURCE_DIR}/resources\"")
  # Match the static OpenCV build without /MD vs /MT command-line warnings.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  # fopen/_wfopen/getenv are used deliberately on Windows-only paths.
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# Recognition core shared by the CLI and the GUI.
add_library(table_rec_core STATIC
  src/recognizer.cpp
  src/mineru_table.cpp
  src/mineru_vlm.cpp
  src/cloud_ocr.cpp
  src/tencent_ocr.cpp
  src/pdf_render.cpp
  src/pdf_text.cpp
  third_party/clipper.cpp)

target_include_directories(table_rec_core PUBLIC
  src
  third_party
  ${PADDLE_ROOT}/include
  ${OPENCV_ROOT}/include
  ${PDFIUM_ROOT}/include)

target_link_directories(table_rec_core PUBLIC
  ${PADDLE_ROOT}/lib
  ${OPENCV_ROOT}/x64/vc17/staticlib
  ${PDFIUM_ROOT}/lib)

# MSVC: statically link the CRT to match the static OpenCV build.
target_compile_options(table_rec_core PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/O2>)
# /W4 /WX makes the highest warning level fatal for our code. It is applied per source
# so vendored translation units can stay at /W0 without cl's "overriding /W4 with /W0"
# command-line warning. /utf-8 is also per source: clipper.cpp is Latin-1, not UTF-8.
set_source_files_properties(src/main.cpp src/recognizer.cpp src/mineru_table.cpp src/mineru_vlm.cpp src/cloud_ocr.cpp src/tencent_ocr.cpp src/pdf_render.cpp src/pdf_text.cpp
  PROPERTIES COMPILE_OPTIONS "/utf-8;/W4;/WX")
set_source_files_properties(third_party/clipper.cpp PROPERTIES COMPILE_OPTIONS "/W0")

# windowscodecs/ole32 back the WIC fallback in src/image_decode.h, which decodes the
# formats the bundled OpenCV has no codec for (WebP, TIFF, HEIC).
target_link_libraries(table_rec_core PUBLIC
  paddle_inference common phi
  opencv_imgcodecs500 opencv_imgproc500 opencv_geometry500
  opencv_flann500 opencv_features500 opencv_core500
  winhttp windowscodecs ole32 bcrypt runtimeobject shcore
  libjpeg-turbo libpng zlib libclapack pdfium.dll)

if (HAS_NATIVE_LLAMA)
  target_compile_definitions(table_rec_core PUBLIC SNAP2EXCEL_ENABLE_LLAMA=1)
  target_include_directories(table_rec_core PUBLIC "${LLAMA_ROOT}/include")
  target_link_directories(table_rec_core PUBLIC "${LLAMA_ROOT}/lib")
  target_link_libraries(table_rec_core PUBLIC llama mtmd ggml)
endif()

# Command-line tool. resources/app.rc gives the console exe the same icon and embedded
# models.json manifest as the GUI, enabling on-demand MinerU VLM / Paddle model downloads.
add_executable(table_rec
  src/main.cpp src/model_fetch.cpp src/mirror_fetch.cpp
  third_party/miniz/miniz.c third_party/microtar/microtar.c
  resources/app.rc)
set_target_properties(table_rec PROPERTIES OUTPUT_NAME "Snap2Excel-PP-cli")
target_compile_definitions(table_rec PRIVATE NOMINMAX)
target_link_libraries(table_rec PRIVATE table_rec_core crypt32)

# Win32 + Direct2D GUI. app.rc embeds resources/app.ico (icon) and resources/models.json
# (the on-demand model downloader manifest).
add_executable(table_rec_gui WIN32
  src/gui.cpp src/model_fetch.cpp src/mirror_fetch.cpp
  third_party/miniz/miniz.c third_party/microtar/microtar.c
  resources/app.rc)
set_target_properties(table_rec_gui PROPERTIES OUTPUT_NAME "Snap2Excel-PP")
target_compile_definitions(table_rec_gui PRIVATE UNICODE _UNICODE NOMINMAX)
# miniz.c and microtar.c use the CRT's fopen; silence MSVC's deprecation warning.
# MINIZ_NO_ZLIB_APIS keeps miniz from exporting zlib-compatible names (crc32, inflate, ...)
# that would collide with the zlib.lib OpenCV already links.
if (MSVC)
  set_source_files_properties(third_party/miniz/miniz.c third_party/microtar/microtar.c
    PROPERTIES COMPILE_OPTIONS "/W0")
endif()
set_source_files_properties(third_party/miniz/miniz.c
  PROPERTIES COMPILE_DEFINITIONS "MINIZ_NO_ZLIB_APIS")
set_source_files_properties(src/gui.cpp src/model_fetch.cpp src/mirror_fetch.cpp
  PROPERTIES COMPILE_OPTIONS "/utf-8;/W4;/WX")
target_link_libraries(table_rec_gui PRIVATE
  table_rec_core
  user32 gdi32 ole32 oleaut32 shell32 advapi32 comctl32 comdlg32 d2d1 dwrite windowscodecs crypt32)

# Both exes embed resources/app.manifest via app.rc; suppress the linker's own manifest.
#
# paddle_inference.dll is delay-loaded: a missing vcomp140.dll, a CPU without AVX, or an
# enterprise policy that blocks the unsigned DLL then fails on the first local recognition
# instead of inside the loader, where the process dies with 0xc0000142 before main() runs
# (see src/runtime_check.h). delayimp.lib provides the thunk helper.
if (MSVC)
  target_link_libraries(table_rec PRIVATE delayimp)
  target_link_libraries(table_rec_gui PRIVATE delayimp)
  set(_delay_flags "/MANIFEST:NO /WX /DELAYLOAD:paddle_inference.dll")
  if (HAS_NATIVE_LLAMA)
    set(_delay_flags "${_delay_flags} /DELAYLOAD:llama.dll /DELAYLOAD:mtmd.dll")
  endif()
  set_target_properties(table_rec table_rec_gui PROPERTIES LINK_FLAGS "${_delay_flags}")
endif()

# mkldnn.dll imports VCOMP140.DLL (the MSVC OpenMP runtime) from the VC++ Redistributable,
# which is not part of Windows. Ship it app-local so a missing or mismatched system copy
# does not fail process startup with 0xC0000142 (STATUS_DLL_INIT_FAILED). The file is
# redistributable with the app. VCToolsRedistDir is set by vcvars64.bat (see build_cmake.bat).
set(_copy_vcomp_cmd "")
if (MSVC)
  if (NOT DEFINED ENV{VCToolsRedistDir})
    message(FATAL_ERROR
      "VCToolsRedistDir is not set; run from vcvars64.bat (build_cmake.bat does this) so "
      "vcomp140.dll can be copied next to the exes.")
  endif()
  file(GLOB _vc_omp_dirs "$ENV{VCToolsRedistDir}x64/*OpenMP*")
  foreach(_vc_omp_dir ${_vc_omp_dirs})
    if (EXISTS "${_vc_omp_dir}/vcomp140.dll")
      set(_copy_vcomp_cmd COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_vc_omp_dir}/vcomp140.dll" "${CMAKE_BINARY_DIR}/vcomp140.dll")
    endif()
  endforeach()
  if (_copy_vcomp_cmd STREQUAL "")
    message(FATAL_ERROR
      "vcomp140.dll not found under $ENV{VCToolsRedistDir}x64/*OpenMP*. mkldnn.dll needs "
      "it at runtime; without it the app fails with 0xC0000142.")
  endif()
endif()

# Runtime DLLs from Paddle Inference must sit next to each exe. Copy once after both
# targets are linked; per-target POST_BUILD copies race when Ninja builds in parallel.
set(_copy_paddle_extra_cmds "")
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/onednn/lib")
  list(APPEND _copy_paddle_extra_cmds
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/onednn/lib"
      "${CMAKE_BINARY_DIR}")
endif()
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/mklml/lib")
  list(APPEND _copy_paddle_extra_cmds
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/mklml/lib"
      "${CMAKE_BINARY_DIR}")
endif()
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cuda/bin")
  list(APPEND _copy_paddle_extra_cmds
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cuda/bin"
      "${CMAKE_BINARY_DIR}")
endif()
add_custom_target(copy_runtime_dlls ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${PADDLE_ROOT}/lib" "${CMAKE_BINARY_DIR}"
  ${_copy_paddle_extra_cmds}
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${PDFIUM_ROOT}/bin/pdfium.dll" "${CMAKE_BINARY_DIR}/pdfium.dll"
  ${_copy_vcomp_cmd}
  DEPENDS table_rec table_rec_gui
  COMMENT "Copying runtime DLLs")

if (EXISTS "${LLAMA_ROOT}/bin")
  add_custom_command(TARGET copy_runtime_dlls POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${LLAMA_ROOT}/bin" "${CMAKE_BINARY_DIR}/llama"
    # The native VLM backend links ggml at load time and delay-loads llama/mtmd, so
    # these loader DLLs must sit next to the exe; backend plugins load from build/llama.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LLAMA_ROOT}/bin/ggml.dll"      "${CMAKE_BINARY_DIR}/ggml.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LLAMA_ROOT}/bin/ggml-base.dll" "${CMAKE_BINARY_DIR}/ggml-base.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LLAMA_ROOT}/bin/libomp.dll"    "${CMAKE_BINARY_DIR}/libomp.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LLAMA_ROOT}/bin/llama.dll"     "${CMAKE_BINARY_DIR}/llama.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LLAMA_ROOT}/bin/mtmd.dll"      "${CMAKE_BINARY_DIR}/mtmd.dll"
    COMMENT "Copying llama.cpp VLM runtime binaries")
endif()
