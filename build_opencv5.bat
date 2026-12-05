@echo off
setlocal
rem Build OpenCV 5.0.0 static libraries (core/geometry/imgproc/imgcodecs) from source.
rem Usage: build_opencv5.bat ^<opencv-source-dir^>     (or set OPENCV_SRC first)
if not "%~1"=="" set "OPENCV_SRC=%~1"
if not defined OPENCV_SRC (
  echo Usage: build_opencv5.bat ^<opencv-source-dir^>  ^(or set OPENCV_SRC to the OpenCV 5.0.0 source tree^)
  exit /b 2
)
rem --- Configure the MSVC x64 environment (no absolute path hard-coded) --------
rem Skip if cl is already available (e.g. from a Developer Command Prompt).
where /q cl
if not errorlevel 1 goto :msvc_ready

if defined VCVARS64 (
  call "%VCVARS64%" >nul 2>&1
  goto :msvc_ready
)

rem Locate Visual Studio without hard-coding a drive or path:
rem  1) registered installs are reported by vswhere (under Program Files (x86));
rem  2) otherwise derive the root from MSBuild.exe on PATH (portable layout).
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do set "VSDIR=%%i"
if not defined VSDIR for /f "delims=" %%m in ('where MSBuild.exe 2^>nul') do set "MB=%%m"
if not defined VSDIR if defined MB call set "VSDIR=%%MB:\MSBuild\Current\Bin\MSBuild.exe=%%"
if defined VSDIR if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" set "VSDIR="
if defined VSDIR call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1

:msvc_ready
where /q cl
if errorlevel 1 echo [!] MSVC 'cl' not found. Run from a Developer Command Prompt, or set VCVARS64 to the path of vcvars64.bat.

cd /d "%OPENCV_SRC%"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release ^
 -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTS=OFF -DBUILD_PERF_TESTS=OFF -DBUILD_EXAMPLES=OFF ^
 -DBUILD_opencv_apps=OFF -DBUILD_JAVA=OFF -DBUILD_opencv_python3=OFF -DWITH_IPP=OFF ^
 -DWITH_OPENCL=OFF -DWITH_OPENEXR=OFF -DWITH_TIFF=OFF -DWITH_WEBP=OFF -DWITH_JPEG=ON -DWITH_PNG=ON ^
 -DWITH_PROTOBUF=OFF -DBUILD_PROTOBUF=OFF -DWITH_ADE=OFF -DWITH_ITT=OFF -DWITH_OPENJPEG=OFF -DWITH_JASPER=OFF -DWITH_FFMPEG=OFF -DWITH_GSTREAMER=OFF -DWITH_MSMF=OFF -DWITH_UNICAP=OFF -DWITH_AVFOUNDATION=OFF -DWITH_EIGEN=OFF ^
 -DBUILD_opencv_dnn=OFF -DBUILD_opencv_highgui=OFF -DBUILD_opencv_videoio=OFF -DBUILD_opencv_video=OFF -DBUILD_opencv_objdetect=OFF -DBUILD_opencv_stitching=OFF -DBUILD_opencv_photo=OFF -DBUILD_opencv_features2d=OFF -DBUILD_opencv_calib3d=OFF -DBUILD_opencv_stereo=OFF -DBUILD_opencv_ptcloud=OFF -DBUILD_opencv_world=OFF -DBUILD_opencv_java=OFF -DBUILD_opencv_js=OFF -DBUILD_opencv_objc=OFF -DBUILD_opencv_python_bindings_generator=OFF -DBUILD_opencv_java_bindings_generator=OFF -DBUILD_opencv_js_bindings_generator=OFF -DBUILD_opencv_objc_bindings_generator=OFF -DBUILD_opencv_python_tests=OFF ^
 -DCMAKE_INSTALL_PREFIX="%~dp0third_party\opencv5_install"
cmake --build build --target install -j 8
