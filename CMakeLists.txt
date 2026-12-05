cmake_minimum_required(VERSION 3.20)
project(table_rec CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Dependencies are vendored under third_party/ (see README.md for how they were produced):
#   third_party/paddle        - Paddle Inference 3.3.1 prebuilt (Windows CPU, VS2019 x64)
#   third_party/opencv5_install - OpenCV 5.0.0 static build (core/geometry/imgproc/imgcodecs)
#   third_party/clipper.{hpp,cpp} - Clipper 6.4.2 (pyclipper's copy, for DB unclip parity)
set(PADDLE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/paddle")
set(OPENCV_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/opencv5_install")

add_executable(table_rec
  src/main.cpp
  third_party/clipper.cpp)

target_include_directories(table_rec PRIVATE
  src
  third_party
  ${PADDLE_ROOT}/include
  ${OPENCV_ROOT}/include)

target_link_directories(table_rec PRIVATE
  ${PADDLE_ROOT}/lib
  ${OPENCV_ROOT}/x64/vc17/staticlib)

# MSVC: statically link the CRT to match the static OpenCV build.
target_compile_options(table_rec PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/MT /O2>)

target_link_libraries(table_rec PRIVATE
  paddle_inference common phi
  opencv_imgcodecs500 opencv_imgproc500 opencv_geometry500
  opencv_flann500 opencv_features500 opencv_core500
  libjpeg-turbo libpng zlib libclapack
  user32 gdi32 ole32 oleaut32 shell32 advapi32)

# Runtime DLLs from Paddle Inference must sit next to the exe.
add_custom_command(TARGET table_rec POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${PADDLE_ROOT}/lib" "$<TARGET_FILE_DIR:table_rec>"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/onednn/lib"
    "$<TARGET_FILE_DIR:table_rec>"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/third_party/install/mklml/lib"
    "$<TARGET_FILE_DIR:table_rec>")
