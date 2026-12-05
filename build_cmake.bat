@echo off
call "<redacted-path>" >nul 2>&1
cd /d <redacted-path>
if exist build_cmake rmdir /s /q build_cmake
rem Use Ninja so CMake does not need to discover a Visual Studio instance.
cmake -S . -B build_cmake -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl
cmake --build build_cmake
