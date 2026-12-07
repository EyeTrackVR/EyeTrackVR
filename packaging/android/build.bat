@echo off
setlocal EnableExtensions EnableDelayedExpansion
REM ==========================================================================
REM  EyeTrackVR Quest app builder (native\quest_app -> one sideloadable APK)
REM
REM    1. Needs a JDK 17+ on PATH (winget install EclipseAdoptium.Temurin.17.JDK)
REM       and git (the calibration scene's source is fetched from GitHub)
REM    2. Finds the Android SDK, or installs its command-line tools, platform
REM       34, build tools, NDK and CMake into %LOCALAPPDATA%\Android\Sdk
REM       (Google's licence prompt is shown once)
REM    3. Uses gradle from PATH, or downloads Gradle 8.9 into
REM       %LOCALAPPDATA%\EyeTrackVR\gradle
REM    4. Runs the unit tests (the Quest's calibration maths against the
REM       desktop app's), then builds release\<version>\EyeTrackVR-<version>-quest.apk
REM
REM  Options:
REM    --install   also install it on the Quest plugged into this PC (adb)
REM
REM  The APK is signed with this machine's Android debug key, so an update
REM  only installs over a build made on the same machine.
REM ==========================================================================

cd /d "%~dp0..\.."
set "REPO=%CD%"
set "INSTALL="
if /i "%~1"=="--install" set "INSTALL=1"

set /p VERSION=<version.txt
if "%VERSION%"=="" (
    echo ERROR: version.txt is empty
    goto :fail
)
REM Same file-name form as build_release.bat ("0.3.0 RC2" -> "0.3.0-RC2").
set "SAFEVERSION=%VERSION: =-%"

echo [1/4] Checking Java ...
where java >nul 2>nul
if errorlevel 1 (
    echo ERROR: Java was not found. Install a JDK 17 or newer, for example:
    echo        winget install EclipseAdoptium.Temurin.17.JDK
    goto :fail
)

where git >nul 2>nul
if errorlevel 1 if not defined ETVR_OVERLAY_SRC (
    echo ERROR: git was not found. Install it ^(winget install Git.Git^), or set
    echo        ETVR_OVERLAY_SRC to an EyeTrackVR-Calibration-Overlay checkout.
    goto :fail
)

echo [2/4] Checking the Android SDK ...
if not defined ANDROID_HOME if defined ANDROID_SDK_ROOT set "ANDROID_HOME=%ANDROID_SDK_ROOT%"
if not defined ANDROID_HOME set "ANDROID_HOME=%LOCALAPPDATA%\Android\Sdk"
set "SDKMANAGER=%ANDROID_HOME%\cmdline-tools\latest\bin\sdkmanager.bat"
if exist "%ANDROID_HOME%\platforms\android-34\android.jar" if exist "%ANDROID_HOME%\build-tools\34.0.0" if exist "%ANDROID_HOME%\ndk\27.2.12479018" if exist "%ANDROID_HOME%\cmake\3.22.1" goto :sdk_ready
if not exist "%SDKMANAGER%" (
    echo Installing the Android command-line tools into %ANDROID_HOME% ...
    set "TOOLS_ZIP=%TEMP%\etvr-android-cmdline-tools.zip"
    set "TOOLS_TMP=%TEMP%\etvr-android-cmdline-tools"
    powershell -NoProfile -Command "$ProgressPreference='SilentlyContinue'; Invoke-WebRequest -Uri 'https://dl.google.com/android/repository/commandlinetools-win-11076708_latest.zip' -OutFile '!TOOLS_ZIP!'"
    if errorlevel 1 goto :fail
    if exist "!TOOLS_TMP!" rmdir /s /q "!TOOLS_TMP!"
    powershell -NoProfile -Command "Expand-Archive -LiteralPath '!TOOLS_ZIP!' -DestinationPath '!TOOLS_TMP!' -Force"
    if errorlevel 1 goto :fail
    if not exist "%ANDROID_HOME%\cmdline-tools" mkdir "%ANDROID_HOME%\cmdline-tools"
    move "!TOOLS_TMP!\cmdline-tools" "%ANDROID_HOME%\cmdline-tools\latest" >nul
    if errorlevel 1 goto :fail
    del /q "!TOOLS_ZIP!" 2>nul
)
echo Installing Android platform 34, build tools, NDK and CMake (accept the licence when asked) ...
call "%SDKMANAGER%" "platform-tools" "platforms;android-34" "build-tools;34.0.0" "ndk;27.2.12479018" "cmake;3.22.1"
if errorlevel 1 goto :fail
:sdk_ready
set "ANDROID_SDK_ROOT=%ANDROID_HOME%"

echo [3/4] Checking Gradle ...
set "GRADLE=gradle"
where gradle >nul 2>nul
if errorlevel 1 (
    set "GRADLE_DIR=%LOCALAPPDATA%\EyeTrackVR\gradle"
    set "GRADLE=!GRADLE_DIR!\gradle-8.9\bin\gradle.bat"
    if not exist "!GRADLE!" (
        echo Downloading Gradle 8.9 ...
        if not exist "!GRADLE_DIR!" mkdir "!GRADLE_DIR!"
        powershell -NoProfile -Command "$ProgressPreference='SilentlyContinue'; Invoke-WebRequest -Uri 'https://services.gradle.org/distributions/gradle-8.9-bin.zip' -OutFile '!GRADLE_DIR!\gradle.zip'; Expand-Archive -LiteralPath '!GRADLE_DIR!\gradle.zip' -DestinationPath '!GRADLE_DIR!' -Force; Remove-Item '!GRADLE_DIR!\gradle.zip'"
        if errorlevel 1 goto :fail
    )
)

echo [4/4] Testing and building the APK ...
call "%GRADLE%" -p "%REPO%\native\quest_app" testReleaseUnitTest assembleRelease "-PetvrVersion=%VERSION%"
if errorlevel 1 goto :fail

set "APK=%REPO%\native\quest_app\app\build\outputs\apk\release\app-release.apk"
if not exist "%APK%" (
    echo ERROR: the build finished but %APK% is missing
    goto :fail
)
set "RELEASE_DIR=%REPO%\release\%SAFEVERSION%"
if not exist "%RELEASE_DIR%" mkdir "%RELEASE_DIR%"
set "OUT=%RELEASE_DIR%\EyeTrackVR-%SAFEVERSION%-quest.apk"
copy /y "%APK%" "%OUT%" >nul
if errorlevel 1 goto :fail

echo.
echo Built %OUT%
if defined INSTALL (
    "%ANDROID_HOME%\platform-tools\adb.exe" install -r "%OUT%"
    if errorlevel 1 goto :fail
) else (
    echo Install it with:  adb install -r "%OUT%"   ^(or packaging\android\build.bat --install^)
)
exit /b 0

:fail
echo.
echo BUILD FAILED
exit /b 1
