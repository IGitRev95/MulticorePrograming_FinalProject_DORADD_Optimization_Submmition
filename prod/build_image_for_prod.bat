@echo off
setlocal

:: Exit immediately if no tag is supplied
if "%~1"=="" (
    echo Error: No tag name supplied.
    echo Usage: %0 ^<tag_name^>
    exit /b 1
)

:: Define configuration variables
set IMAGE_NAME=multicore_prog_fp
set REGISTRY=doocksxi95
set VERSION=%~1
set TAG=%REGISTRY%/%IMAGE_NAME%:%VERSION%
:: set LATEST_TAG=%REGISTRY%/%IMAGE_NAME%:latest

echo 🔨 Building Docker image: %TAG%...

:: Build the Docker image
:: --pull forces Docker to check for newer base image versions
@REM docker build --pull --no-cache -f "%~dp0dockerfile" -t "%TAG%" "%~dp0.."
docker build --pull -f "%~dp0dockerfile" -t "%TAG%" "%~dp0.."

:: Check if the build command failed
if %ERRORLEVEL% NEQ 0 (
    echo ❌ Error: Docker build failed.
    exit /b %ERRORLEVEL%
)

echo ✅ Build completed successfully!

:: Optional: Uncomment below to automate pushing to a registry
:: echo 🚀 Pushing images to registry...
:: docker push "%TAG%"
:: docker push "%LATEST_TAG%"