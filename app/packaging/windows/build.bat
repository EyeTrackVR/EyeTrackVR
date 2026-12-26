@echo off
setlocal EnableExtensions DisableDelayedExpansion
REM Builds the C++ app for Windows x64. Double-click it, or run it with:
REM   --tests         run the tests too
REM   --release       mark it as a release (in-app updates on, developer options hidden)
REM   --no-installer  only the folder
REM   --no-pause      close when done
REM Result: build\app\windows\EyeTrackVR\EyeTrackVR.exe, and the installer beside that folder when Inno Setup 6 is there

pushd "%~dp0..\..\.."
set "REPO=%CD%"
set "TESTS="
set "RELEASE=OFF"
set "INSTALLER=1"
set "PAUSE=1"
set "TESTS_FAILED="
:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="--tests" set "TESTS=1" & shift & goto :parse_args
if /i "%~1"=="--release" set "RELEASE=ON" & shift & goto :parse_args
if /i "%~1"=="--no-installer" set "INSTALLER=" & shift & goto :parse_args
if /i "%~1"=="--no-pause" set "PAUSE=" & shift & goto :parse_args
echo ERROR: unknown option "%~1"
goto :fail
:args_done

echo.
echo [1/6] Checking the tools ...
set "TOO_LONG=%REPO:~70%"
if defined TOO_LONG (
    echo ERROR: the folder name is too long for Windows build tools: "%REPO%"
    echo Move it to a short one, such as C:\EyeTrackVR
    goto :fail
)
where git >nul 2>&1
if errorlevel 1 (
    echo ERROR: Git is missing. Install it from https://git-scm.com/download/win and run this again.
    goto :fail
)
if "%RELEASE%"=="OFF" goto :tree_done
REM As in packaging\build_release.bat: a release is built from a commit
set "DIRTY="
for /f "delims=" %%l in ('git status --porcelain') do set "DIRTY=1"
if defined DIRTY (
    echo ERROR: there are uncommitted files. Commit or remove them, or build without --release.
    goto :fail
)
:tree_done
set "VS="
set "VS_INSTALLER=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
if not exist "%VS_INSTALLER%\vswhere.exe" goto :no_vs
pushd "%VS_INSTALLER%"
for /f "usebackq delims=" %%i in (`.\vswhere.exe -latest -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
popd
if not defined VS goto :no_vs
set "CMAKE_DIR=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
if exist "%CMAKE_DIR%\cmake.exe" set "PATH=%CMAKE_DIR%;%PATH%"
where cmake >nul 2>&1
if errorlevel 1 (
    echo ERROR: CMake is missing. In the Visual Studio Installer add "C++ CMake tools for Windows".
    goto :fail
)

REM A clone without Git LFS has small text files in place of the models
findstr /b /m /c:"version https://git-lfs" eyetrackapp\assets\models\*.onnx >nul 2>&1
if errorlevel 1 goto :models_done
echo     Downloading the models ^(Git LFS^) ...
git lfs pull --include "eyetrackapp/assets/models/*"
if errorlevel 1 (
    echo ERROR: the models are missing. Get this folder with "git clone", not as a ZIP, with Git LFS installed.
    goto :fail
)
:models_done

echo.
echo [2/6] Getting vcpkg ...
REM The commit that app\vcpkg.json takes its library versions from
set "VCPKG_COMMIT="
for /f "tokens=1,2 delims=:, " %%a in (app\vcpkg.json) do if "%%~a"=="builtin-baseline" set "VCPKG_COMMIT=%%~b"
if not defined VCPKG_COMMIT (
    echo ERROR: no builtin-baseline in app\vcpkg.json
    goto :fail
)
set "VCPKG_ROOT=%REPO%\build\vcpkg"
set "VCPKG_VISUAL_STUDIO_PATH=%VS%"
set "VCPKG_DISABLE_METRICS=1"
if exist "%VCPKG_ROOT%\vcpkg.exe" if exist "%VCPKG_ROOT%\.ready-%VCPKG_COMMIT%" goto :vcpkg_done
if not exist "%VCPKG_ROOT%\.git" git init -q "%VCPKG_ROOT%"
git -C "%VCPKG_ROOT%" fetch -q --depth 1 https://github.com/microsoft/vcpkg %VCPKG_COMMIT%
if errorlevel 1 (
    echo ERROR: could not download vcpkg. Check the internet connection and run this again.
    goto :fail
)
git -C "%VCPKG_ROOT%" -c advice.detachedHead=false checkout -q --force %VCPKG_COMMIT%
if errorlevel 1 goto :fail
call "%VCPKG_ROOT%\bootstrap-vcpkg.bat" -disableMetrics
if errorlevel 1 goto :fail
if not exist "%VCPKG_ROOT%\vcpkg.exe" goto :fail
type nul > "%VCPKG_ROOT%\.ready-%VCPKG_COMMIT%"
:vcpkg_done

echo.
echo [3/6] Building the app (slow the first time: OpenCV is built too) ...
cmake -P app\packaging\windows\fetch_overlay.cmake
if errorlevel 1 goto :fail
pushd app
cmake --preset windows-release -DETVR_RELEASE_BUILD=%RELEASE% && cmake --build --preset windows-release --parallel --target EyeTrackVR etvr_runtime_dlls
if errorlevel 1 goto :fail
if not defined TESTS goto :tests_done
echo.
echo     Building and running the tests ...
REM Goes on after a failure, so that one run shows all that is wrong
cmake --build --preset windows-release --parallel
if errorlevel 1 set "TESTS_FAILED=1"
ctest --preset windows-release
if errorlevel 1 set "TESTS_FAILED=1"
:tests_done
popd

echo.
echo [4/6] Building the SteamVR driver and the OpenXR layer ...
call :native steamvr_driver eyetrackvr\bin\win64\driver_eyetrackvr.dll
if errorlevel 1 goto :fail
call :native openxr_layer eyetrackvr_openxr_layer\XR_APILAYER_EYETRACKVR_eye_gaze.dll
if errorlevel 1 goto :fail

echo.
echo [5/6] Collecting the app folder ...
set "OUT=%REPO%\build\app\windows"
if exist "%OUT%\EyeTrackVR" rmdir /s /q "%OUT%\EyeTrackVR"
if exist "%OUT%\EyeTrackVR" (
    echo ERROR: files in "%OUT%\EyeTrackVR" are in use. Close EyeTrackVR and SteamVR and run this again.
    goto :fail
)
cmake --install build\app\windows-release --config Release --component EyeTrackVR --prefix "%OUT%\EyeTrackVR" >nul
if errorlevel 1 goto :fail
for %%f in (EyeTrackVR.exe onnxruntime.dll DirectML.dll msvcp140.dll msvcp140_1.dll vcruntime140.dll vcruntime140_1.dll lang\en.toml tools\EyeTrackVR-Overlay.exe tools\openvr_api.dll) do if not exist "%OUT%\EyeTrackVR\%%f" (
    echo ERROR: %%f is missing from the app folder
    goto :fail
)

echo.
echo [6/6] Building the installer ...
del /q "%OUT%\EyeTrackVR-Setup-*.exe" 2>nul
if not defined INSTALLER goto :done
if not defined ISCC if exist "%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe" set "ISCC=%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe"
if not defined ISCC if exist "%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" set "ISCC=%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe"
if not defined ISCC (
    echo     Skipped: Inno Setup 6 is not installed ^(https://jrsoftware.org/isdl.php^). The app folder works without it.
    goto :done
)
"%ISCC%" /Qp app\packaging\windows\installer.iss
if errorlevel 1 goto :fail

:done
if defined TESTS_FAILED (
    echo ERROR: the tests failed, see above. The app was built all the same.
    goto :fail
)
echo.
echo DONE. Start it with:
echo   "%OUT%\EyeTrackVR\EyeTrackVR.exe"
for %%f in ("%OUT%\EyeTrackVR-Setup-*.exe") do echo Installer: "%%~ff"
if defined PAUSE pause
exit /b 0

:native
if exist "build\%1" rmdir /s /q "build\%1"
if exist "build\%1" (
    echo ERROR: files in "build\%1" are in use. Close SteamVR and VR games and run this again.
    exit /b 1
)
cmake -S "native\%1" -B "build\%1" -G "Visual Studio 17 2022" -A x64 >nul
if errorlevel 1 exit /b 1
cmake --build "build\%1" --config Release --parallel
if errorlevel 1 exit /b 1
if not exist "build\%1\%2" (
    echo ERROR: %2 was not built
    exit /b 1
)
exit /b 0

:no_vs
echo ERROR: Visual Studio 2022 with C++ is missing. Install the free Community edition or the Build Tools from
echo https://visualstudio.microsoft.com/vs/older-downloads/ with "Desktop development with C++" and run this again.

:fail
echo.
echo ******************** BUILD FAILED ********************
if defined PAUSE pause
exit /b 1
