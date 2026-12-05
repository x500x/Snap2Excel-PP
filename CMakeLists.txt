cmake_minimum_required(VERSION 3.20)
project(table_rec CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Dependencies are vendored under third_party/ (see README.md for how they were produced):
#   third_party/paddle          - Paddle Inference 3.3.1 prebuilt (Windows CPU, VS2019 x64)
#   third_party/opencv5_install - OpenCV 5.0.0 static build (core/geometry/imgproc/imgcodecs)
#   third_party/clipper.{hpp,cpp} - Clipper 6.4.2 (pyclipper's copy, for DB unclip parity)
set(PADDLE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/paddle")
set(OPENCV_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/opencv5_install")

# Recognition core shared by the CLI and the GUI.
add_library(table_rec_core STATIC
  src/recognizer.cpp
  third_party/clipper.cpp)

target_include_directories(table_rec_core PUBLIC
  src
  third_party
  ${PADDLE_ROOT}/include
  ${OPENCV_ROOT}/include)

target_link_directories(table_rec_core PUBLIC
  ${PADDLE_ROOT}/lib
  ${OPENCV_ROOT}/x64/vc17/staticlib)

# MSVC: statically link the CRT to match the static OpenCV build.
target_compile_options(table_rec_core PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/MT /O2>)
# Our sources are UTF-8 (Chinese UI strings); clipper.cpp is Latin-1, so /utf-8 is applied
# per source file rather than per target.
set_source_files_properties(src/recognizer.cpp PROPERTIES COMPILE_OPTIONS "/utf-8")

target_link_libraries(table_rec_core PUBLIC
  paddle_inference common phi
  opencv_imgcodecs500 opencv_imgproc500 opencv_geometry500
  opencv_flann500 opencv_features500 opencv_core500
  libjpeg-turbo libpng zlib libclapack)

# Command-line tool.
add_executable(table_rec src/main.cpp)
target_link_libraries(table_rec PRIVATE table_rec_core)

# Win32 + Direct2D GUI. app.rc embeds resources/app.ico as the window/exe icon.
add_executable(table_rec_gui WIN32 src/gui.cpp resources/app.rc)
target_compile_definitions(table_rec_gui PRIVATE UNICODE _UNICODE NOMINMAX)
target_compile_options(table_rec_gui PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_link_libraries(table_rec_gui PRIVATE
  table_rec_core
  user32 gdi32 ole32 oleaut32 shell32 advapi32 comctl32 comdlg32 d2d1 dwrite windowscodecs)

# Runtime DLLs from Paddle Inference must sit next to each exe.
foreach(target table_rec table_rec_gui)
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${PADDLE_ROOT}/lib" "$<TARGET_FILE_DIR:${target}>"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/onednn/lib"
      "$<TARGET_FILE_DIR:${target}>"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/mklml/lib"
      "$<TARGET_FILE_DIR:${target}>")
endforeach()
